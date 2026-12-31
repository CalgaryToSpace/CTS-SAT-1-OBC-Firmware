"""Host-side test of zip_folder_blob. Run with `make test` in this folder."""

import io
import json
import random
import struct
import subprocess
import zipfile
from pathlib import Path

HERE = Path(__file__).parent
BUILD = HERE / "build"
FIRMWARE = HERE / "../../../../firmware/Core"
PROGRAM = BUILD / "test_zip_folder_host"


def build() -> None:
    stub_dir = BUILD / "host_stubs"
    stub_dir.mkdir(parents=True, exist_ok=True)
    (stub_dir / "FreeRTOS.h").write_text(
        "#pragma once\n#include <stddef.h>\nvoid *pvPortMalloc(size_t);\nvoid vPortFree(void *);\n"
    )
    subprocess.run(
        [
            "gcc",
            "-g",
            "-Wall",
            "-Wextra",
            "-fsanitize=address,undefined",
            "-fno-sanitize=alignment",
        ]
        + [f"-I{stub_dir}", f"-I{FIRMWARE}/Inc", "-o", PROGRAM]
        + [HERE / "test_zip_folder_host.c", HERE / "../zip_folder_blob_main.c"]
        + [FIRMWARE / "Src/littlefs/lfs.c", FIRMWARE / "Src/littlefs/lfs_util.c"],
        check=True,
    )


def run(
    files: dict, args: str, ms_per_read: int = 0, fail_after: int = -1, malloc_fail_after: int = -1
):
    """Returns (return code, response, files left in the LFS root, zip bytes)."""
    stdin = b"".join(
        f"{path} {-1 if data is None else len(data)}\n".encode() + (data or b"")
        for path, data in files.items()
    )
    result = subprocess.run(
        [PROGRAM, args, str(ms_per_read), str(fail_after), str(malloc_fail_after)],
        input=stdin,
        capture_output=True,
    )
    stderr = result.stderr.decode()
    assert result.returncode == 0, (
        stderr
    )  # Includes AddressSanitizer errors (e.g., a file left open).
    first_line, *root_files = stderr.splitlines()
    code, response = first_line.split(" ", 1)
    return int(code), response, root_files, result.stdout


def check_zip(
    zip_bytes: bytes,
    expected: dict,
    folder: str = "cam",
    suffix: str = "",
    recursive: bool = False,
) -> None:
    # The file counts in the end record, which zipfile doesn't check. Includes _zip_info.json.
    assert struct.unpack("<HH", zip_bytes[-14:-10]) == (len(expected) + 1, len(expected) + 1)
    with zipfile.ZipFile(io.BytesIO(zip_bytes)) as z:
        assert z.testzip() is None
        assert z.namelist()[0] == "_zip_info.json"
        assert json.loads(z.read("_zip_info.json")) == {
            "blob": "zip_folder_v1",
            "epoch_ms": 1794882891345,
            "utc": "2026-11-17T023451Z",
            "sync_src": "G",
            "folder": folder,
            "suffix_filter": suffix,
            "recursive": recursive,
        }
        assert {name: z.read(name) for name in z.namelist()[1:]} == expected


def partial_marker(info: dict, skipped: str = "", incomplete: bool = False) -> dict:
    """The extra file which is in the zip if anything was left out."""
    text = (
        f"Partial zip: {info['files_added']} files added, {info['files_failed']} files skipped, "
        f"{info['folders_skipped']} folders skipped.{' Not all are listed.' if incomplete else ''}\n"
    )
    if info["hit_time_limit"]:
        text += f"Hit the 50000 ms time limit. Last file added: {info['last_file']}\n"
    return {"_PARTIAL_ZIP.txt": (text + skipped).encode()}


def make_jpg(datetime: str, contents: bytes = b"image data") -> bytes:
    """Make a .jpg with the same EXIF layout as the camera_capture blob writes."""
    ifd0_strings = [
        (0x010F, "CalgaryToSpace"),
        (0x0110, "FrontierSat (CTS-SAT-1) piCAM"),
        (0x0131, "camera_capture_v3"),
        (0x0132, datetime),
    ]
    sub_ifd_offset = 8 + 2 + 12 * 6 + 4
    data_offset = sub_ifd_offset + 2 + 12 * 2 + 4
    data = b""

    def string_entry(tag: int, value: str) -> bytes:
        nonlocal data
        raw = value.encode() + b"\0"
        entry = struct.pack(">HHII", tag, 2, len(raw), data_offset + len(data))
        data += raw + b"\0" * (len(raw) % 2)
        return entry

    entries = b"".join(string_entry(*s) for s in ifd0_strings)
    sub_entries = string_entry(0x9003, datetime) + string_entry(0x9011, "+00:00")
    description = b'{"blob":"camera_capture_v3","epoch_ms":1}' + b" " * 900 + b"\0"
    tiff = b"MM\x00\x2a" + struct.pack(">IH", 8, 6)
    tiff += struct.pack(">HHII", 0x010E, 2, len(description), data_offset + len(data)) + entries
    tiff += struct.pack(">HHIII", 0x8769, 4, 1, sub_ifd_offset, 0)
    tiff += struct.pack(">H", 2) + sub_entries + bytes(4) + data + description
    return b"\xff\xd8\xff\xe1" + struct.pack(">H", 8 + len(tiff)) + b"Exif\0\0" + tiff + contents


def main() -> None:
    build()
    rng = random.Random(1)
    jpgs = {
        f"2026-11-17_0234{i:02}.jpg": rng.randbytes(rng.randint(10_000, 50_000)) for i in range(40)
    }
    jpgs |= {"empty.jpg": b"", "one.jpg": b"x", "exactly_512.jpg": bytes(512)}
    others = {"raw.img": b"img", "jpg": b"shorter than the suffix"}
    files = {"cam": None, "cam/sub.jpg": None}
    files |= {f"cam/{name}": data for name, data in (jpgs | others).items()}

    # Suffix filter. Subfolders are skipped, even if they match.
    code, response, root, zip_bytes = run(files, "cam;out.zip;suffix_filter=.jpg")
    assert code == 0, response
    info = json.loads(response)
    assert (info["files_added"], info["files_failed"], info["hit_time_limit"]) == (
        len(jpgs),
        0,
        False,
    )
    assert info["zip_size"] == len(zip_bytes)
    assert root == ["/cam", "/out.zip"]  # No temporary files.
    check_zip(zip_bytes, jpgs, suffix=".jpg")
    (BUILD / "test_output.zip").write_bytes(zip_bytes)  # For trying other zip tools on.

    # Recursion. The suffix only applies to files, not folders.
    tree = {
        "a.jpg": b"top",
        "z.jpg": b"top, after the subfolders",
        "sub/a.jpg": b"same name",
        "sub/raw.img": b"img",
        "sub/x/a.jpg": bytes(5000),
        "sub/x/y/deepest.jpg": b"4 levels",
        "sub/x/y/w/too_deep.jpg": b"5 levels",
        "sub2/b.jpg": b"after going back up",
    }
    tree_files = {"cam": None}
    tree_files |= {
        f"cam/{d}": None for d in ("empty", "sub", "sub/x", "sub/x/y", "sub/x/y/w", "sub2")
    }
    tree_files |= {f"cam/{name}": data for name, data in tree.items()}
    for folder in ("cam", "/cam/"):
        code, response, root, zip_bytes = run(
            tree_files, f"{folder};out.zip;suffix_filter=.jpg;recursive=true"
        )
        assert code == 0, response
        assert json.loads(response)["folders_skipped"] == 1
        assert root == ["/cam", "/out.zip"]
        check_zip(
            zip_bytes,
            {k: v for k, v in tree.items() if k.endswith(".jpg") and "too_deep" not in k}
            | partial_marker(
                json.loads(response), "Skipped folder sub/x/y/w: nested too deeply (lfs_err=0)\n"
            ),
            folder=folder,
            suffix=".jpg",
            recursive=True,
        )
    code, response, root, zip_bytes = run(tree_files, "cam;out.zip;recursive=false")
    assert code == 0 and json.loads(response)["folders_skipped"] == 0, response
    check_zip(zip_bytes, {k: v for k, v in tree.items() if "/" not in k})

    # More skipped folders than fit in the list. No lines are cut off.
    deep = {"cam": None, "cam/a": None, "cam/a/b": None, "cam/a/b/c": None, "cam/1.jpg": b"x"}
    deep |= {f"cam/a/b/c/{'long_folder_name' * 4}_{i:02}": None for i in range(40)}
    code, response, root, zip_bytes = run(deep, "cam;out.zip;recursive=true")
    assert code == 0, response
    info = json.loads(response)
    assert (info["files_added"], info["folders_skipped"]) == (1, 40)
    lines = [
        f"Skipped folder {k[4:]}: nested too deeply (lfs_err=0)\n"
        for k in deep
        if k.count("/") == 4
    ]
    listed = lines[: 2047 // len(lines[0])]
    check_zip(
        zip_bytes,
        {"1.jpg": b"x"} | partial_marker(info, "".join(listed), incomplete=True),
        recursive=True,
    )

    # When not recursive, the zip can go in a subfolder.
    code, response, root, _ = run(files, "cam;cam/sub.jpg/out.zip;suffix_filter=.jpg")
    assert (code, root) == (0, ["/cam"]), response

    # Time limit while in a subfolder.
    slow = {"cam": None, "cam/a": None, "cam/a/b": None}
    slow |= {f"cam/a/b/{i}.jpg": bytes(50_000) for i in range(30)}
    code, response, root, zip_bytes = run(slow, "cam;out.zip;recursive=true", ms_per_read=100)
    assert code == 0, response
    info = json.loads(response)
    assert info["hit_time_limit"] and info["last_file"].startswith("a/b/")
    added = sorted(f"a/b/{i}.jpg" for i in range(30))[: info["files_added"]]
    check_zip(
        zip_bytes, {name: bytes(50_000) for name in added} | partial_marker(info), recursive=True
    )
    (BUILD / "test_output_partial.zip").write_bytes(zip_bytes)

    # Timestamps, from the EXIF metadata.
    unknown = (1980, 1, 1, 0, 0, 0)
    dated = {
        "normal.jpg": (
            make_jpg("2026:11:17 02:34:51"),
            (2026, 11, 17, 2, 34, 50),
        ),  # 2-second resolution.
        "max.jpg": (make_jpg("2107:12:31 23:59:59"), (2107, 12, 31, 23, 59, 58)),
        "clock_not_set.jpg": (make_jpg("1970:01:01 00:05:00"), unknown),
        "blank.jpg": (make_jpg("    :  :     :  :  "), unknown),
        "invalid.jpg": (make_jpg("2026:13:01 00:00:00"), unknown),
        "no_exif.jpg": (b"\xff\xd8\xff\xdb" + b"2026:11:17 02:34:51\0", unknown),
        "cut_off.jpg": (make_jpg("2026:11:17 02:34:51")[:200], unknown),
        "tiny.jpg": (b"\xff\xd8\xff\xe1", unknown),
        "empty.jpg": (b"", unknown),
        "text.txt": (b"2026:11:17 02:34:51\0", unknown),
    }
    dated_files = {"cam": None} | {f"cam/{name}": data for name, (data, _) in dated.items()}
    code, response, root, zip_bytes = run(dated_files, "cam;out.zip")
    assert code == 0, response
    check_zip(zip_bytes, {name: data for name, (data, _) in dated.items()})
    with zipfile.ZipFile(io.BytesIO(zip_bytes)) as z:
        for info in z.infolist()[1:]:
            assert info.date_time == dated[info.filename][1], info
    (BUILD / "test_output_dated.zip").write_bytes(zip_bytes)

    # No suffix.
    code, response, root, zip_bytes = run(files, "/cam/;/out.zip")
    assert code == 0, response
    assert root == ["/cam", "/out.zip"]
    check_zip(zip_bytes, jpgs | others, folder="/cam/")

    # Time limit: still a valid zip, with only some of the files.
    code, response, root, zip_bytes = run(files, "cam;out.zip;suffix_filter=.jpg", ms_per_read=100)
    assert code == 0, response
    info = json.loads(response)
    assert info["hit_time_limit"] and 0 < info["files_added"] < len(jpgs)
    names = sorted(jpgs)[: info["files_added"]]
    assert info["last_file"] == names[-1]
    check_zip(
        zip_bytes, {name: jpgs[name] for name in names} | partial_marker(info), suffix=".jpg"
    )

    # The longest possible folder path and suffix still fit in _zip_info.json.
    long_folder, long_suffix = "f" * 199, "s" * 32
    code, response, root, zip_bytes = run(
        {long_folder: None, f"{long_folder}/{long_suffix}": b"x"},
        f"{long_folder};out.zip;suffix_filter={long_suffix}",
    )
    assert code == 0, response
    check_zip(zip_bytes, {long_suffix: b"x"}, folder=long_folder, suffix=long_suffix)

    # Never overwrites an existing file.
    code, response, root, zip_bytes = run(
        files | {"out.zip": b"precious"}, "cam;out.zip;suffix_filter=.jpg"
    )
    assert (code, zip_bytes) == (23, b"precious"), response

    # Other errors leave nothing behind.
    for args, expected_code in {
        "nope;out.zip": 20,
        "cam;nope/out.zip": 21,
        "cam;cam/out.zip": 22,
        "/cam/;./cam/out.zip": 22,
        "/;out.zip": 22,
        "cam;out.zip;suffix_filter=.png": 29,
        "cam": 135,
        "cam;out.zip;.jpg": 136,
        "cam;out.zip;suffix_filter=": 136,
        "cam;out.zip;suffix=.jpg": 136,
        f"cam;out.zip;suffix_filter={'a' * 33}": 136,
        "cam;out.zip;recursive=yes": 136,
        "cam;out.zip;other=1": 136,
        f"cam;out.zip;suffix_filter={'a' * 60}": 136,
        f"cam;{'a' * 250};suffix_filter=.jpg": 136,
        "cam;cam/sub.jpg/out.zip;recursive=true": 22,
        "/;cam/sub.jpg/out.zip;recursive=true": 22,
    }.items():
        code, response, root, _ = run(files, args)
        assert (code, root) == (expected_code, ["/cam"]), (args, code, response, root)

    # A flash write failure at any point: either a complete zip, or an error and no zip.
    small = {"cam": None} | {f"cam/{i}.jpg": rng.randbytes(9000) for i in range(3)}
    error_count = 0
    for fail_after in range(40):
        code, response, root, zip_bytes = run(
            small, "cam;out.zip;suffix_filter=.jpg", fail_after=fail_after
        )
        if code == 0:  # Also checks that there's no partial marker.
            check_zip(
                zip_bytes,
                {Path(k).name: v for k, v in small.items() if v is not None},
                suffix=".jpg",
            )
        else:
            error_count += 1
            assert "/out.zip" not in root, (fail_after, response, root)
    assert error_count > 0

    # Same for a malloc failure, except that a file is left out if LittleFS can't open it.
    error_count = skipped_count = 0
    for fail_after in range(12):
        code, response, root, zip_bytes = run(small, "cam;out.zip", malloc_fail_after=fail_after)
        if code == 0:
            info = json.loads(response)
            assert info["files_added"] + info["files_failed"] == 3
            with zipfile.ZipFile(io.BytesIO(zip_bytes)) as z:
                assert z.testzip() is None
                assert len(z.namelist()) == 1 + info["files_added"] + (info["files_failed"] > 0)
                if info["files_failed"] > 0:
                    skipped_count += 1
                    skipped = {f"{i}.jpg" for i in range(3)} - set(z.namelist())
                    line = f"Skipped file {skipped.pop()}: can't open (lfs_err=-12)\n"
                    assert (
                        z.read("_PARTIAL_ZIP.txt")
                        == partial_marker(info, line)["_PARTIAL_ZIP.txt"]
                    )
        else:
            error_count += 1
            assert "lfs_err=-12" in response and "/out.zip" not in root, (
                fail_after,
                response,
                root,
            )
    assert error_count > 0 and skipped_count == 3

    # Limit on the index's heap usage.
    for file_count, expected_code in ((500, 0), (700, 26)):
        many = {"cam": None} | {f"cam/2026-11-17_{i:06}.jpg": b"x" for i in range(file_count)}
        code, response, root, zip_bytes = run(many, "cam;out.zip")
        assert code == expected_code, response
        if code == 0:
            check_zip(zip_bytes, {Path(k).name: v for k, v in many.items() if v is not None})
        else:
            assert "lfs_err=-12" in response and root == ["/cam"], (response, root)

    print("All zip_folder_blob tests passed.")


if __name__ == "__main__":
    main()
