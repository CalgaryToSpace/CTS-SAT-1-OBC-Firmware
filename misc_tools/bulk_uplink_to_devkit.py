"""Bulk uplink one or more files to a local devkit with telecommands.

Run with:

```bash
uv run misc_tools/bulk_uplink_to_devkit.py ./firmware/build/debug/CTS-SAT-1_FW.bin -o firmware.bin --port <uart_port>

# Several files (one -o path per file; the directories must already exist on the devkit):
uv run misc_tools/bulk_uplink_to_devkit.py a.jpg b.jpg -o camera/a.jpg camera/b.jpg --port <uart_port>

# Current fastest working settings on UART yields 526 B/s (default settings).

# ELF: 2.23MB file at that speed takes 1h45m (which is 11x 10-minute passes). <2 weeks.
# BIN: 277kB file at that speed takes 13 minutes (only 2 passes). Very good.
```

"""

# /// script
# dependencies = [
#   "loguru",
#   "pyserial",
#   "tqdm",
# ]
# ///

import argparse
import base64
import hashlib
import sys
import time
from pathlib import Path

import serial
from loguru import logger
from tqdm import tqdm


def _send_simple_slow_command(ser: serial.Serial, command: str, *, delay: float = 1.0) -> bytes:
    ser.write(command.encode("ascii"))
    logger.debug(f"Sending: {command}")
    time.sleep(delay)
    response_bytes = ser.read(ser.in_waiting)

    try:
        logger.debug(f"Response: {response_bytes.decode()}")
    except UnicodeDecodeError:
        logger.debug("Response: " + str(response_bytes))

    time.sleep(0.25)

    return response_bytes


def _read_response(ser: serial.Serial, *, timeout: float) -> bytes:
    """Read until the end of a telecommand response (its second "=====" line), or the timeout."""
    response_bytes = b""
    deadline = time.monotonic() + timeout
    while response_bytes.count(b"=" * 26 + b"\n") < 2 and time.monotonic() < deadline:
        response_bytes += ser.read(ser.in_waiting or 1)
    return response_bytes


def _send_command(ser: serial.Serial, command: str, *, timeout: float = 15) -> bytes:
    """Send a telecommand and wait for its response, so that replies can't get out of step."""
    ser.reset_input_buffer()
    ser.write(command.encode("ascii"))
    logger.debug(f"Sending: {command}")
    response_bytes = _read_response(ser, timeout=timeout)
    logger.debug(f"Response: {response_bytes.decode(errors='replace')}")
    return response_bytes


def send_file_over_uart(
    ser: serial.Serial,
    input_file_path: Path,
    *,
    output_file: str,
    chunk_size: int,
    ack_timeout: float,
) -> bool:
    """Send one file. Returns whether every chunk was ACKed and the SHA256 hash matches."""
    open_response = _send_command(
        ser, f"CTS1+comms_bulk_uplink_open_file({output_file},truncate)!"
    )
    if b"opened successfully" not in open_response:
        logger.error(f"Could not open {output_file} on the devkit: {open_response!r}")
        return False

    with (
        input_file_path.open("rb") as f,
        tqdm(total=input_file_path.stat().st_size, unit="B", unit_scale=True) as progress_bar,
    ):
        logger.info(
            f"Starting file uplink: {input_file_path} to {output_file} "
            f"({input_file_path.stat().st_size:,} bytes)"
        )
        chunk_index = 0
        ack_count: int = 0
        while True:
            chunk = f.read(chunk_size)
            if not chunk:
                logger.info("End of file reached")
                break

            # Base64 encode the chunk
            b64_data = base64.b64encode(chunk).decode("ascii")

            # Construct message
            message = f"CTS1+bulkup64({b64_data})!"

            # Send over UART (add newline if protocol expects it)
            ser.write(message.encode("ascii"))
            logger.debug(f"Sent chunk {chunk_index}: {message}")

            progress_bar.update(len(chunk))

            # Wait for the full response. Sending during a slow flash write (~2.5 sec to find a
            # free block) makes the write fail.
            incoming_bytes = _read_response(ser, timeout=ack_timeout)
            logger.debug(f"Resp: {incoming_bytes.decode(errors='replace')}")

            chunk_index += 1

            # On the actual satellite, the better way to manage this is with the unique uplink
            # message ID timestamps, which are included in each downlink packet.
            if f"=\n{len(chunk)}\n==".encode() not in incoming_bytes:
                logger.error(f"No ACK for chunk {chunk_index - 1}. Stopping: {incoming_bytes!r}")
                break
            ack_count += 1

    _send_command(ser, "CTS1+comms_bulk_uplink_close_file()!")

    hash_on_satellite = _send_command(
        ser,
        f"CTS1+fs_read_file_sha256_hash_json({output_file},0,0)!",
        # Calculating the whole hash can be quite slow, especially for very large files.
        timeout=60,
    )

    hash_on_disk = hashlib.sha256(input_file_path.read_bytes()).hexdigest()
    logger.info(f"SHA256 hash of input file (computer-side): {hash_on_disk}")

    hash_matches = hash_on_disk.lower().encode() in hash_on_satellite.lower()
    if hash_matches:
        logger.success("SHA256 hash of input file matches hash on satellite.")
    else:
        logger.error("SHA256 hash of input file does NOT match hash on satellite.")

    if ack_count != chunk_index:
        logger.error(
            f"Final ACK count mismatch. "
            f"{ack_count} ACKs for {chunk_index} chunks."
        )
    else:
        logger.success(f"Final ACK count matches the number of chunks sent ({chunk_index}).")

    return hash_matches and ack_count == chunk_index


def send_files_over_uart(
    files: list[tuple[Path, str]],
    *,
    uart_port: str,
    baudrate: int,
    chunk_size: int,
    ack_timeout: float,
) -> bool:
    """Send (input path, output path) pairs, then reboot once. Returns whether all succeeded."""
    failed_files: list[str] = []
    with serial.Serial(
        port=uart_port,
        baudrate=baudrate,
        timeout=1,
        write_timeout=1,
    ) as ser:
        logger.info(f"Opened UART {uart_port} @ {baudrate} baud")

        time.sleep(1)
        logger.debug(f"Purging incoming serial buffer: {ser.read(ser.in_waiting)}")

        _send_command(ser, "CTS1+comms_bulk_uplink_close_file()!")

        # Find ways to increase execution speed.
        _send_command(
            ser, "CTS1+config_set_int_var(AX100_enable_downlink_inhibited_uart_logs,0)!"
        )
        _send_command(ser, "CTS1+config_set_int_var(TASK_heartbeat_period_ms,0)!")
        _send_command(
            # Equivalent on-orbit: TCMD_handle_ax100_tcmds_interval_ms
            ser,
            "CTS1+config_set_int_var(TCMD_handle_umbilical_tcmds_interval_ms,20)!",
        )
        _send_command(ser, "CTS1+log_set_sink_enabled_state(4,0)!")  # Disable UART.

        for file_num, (input_file_path, output_file) in enumerate(files, start=1):
            if send_file_over_uart(
                ser,
                input_file_path,
                output_file=output_file,
                chunk_size=chunk_size,
                ack_timeout=ack_timeout,
            ):
                logger.success(f"[{file_num}/{len(files)}] OK: {output_file}")
            else:
                logger.error(f"[{file_num}/{len(files)}] FAILED: {output_file}")
                failed_files.append(output_file)

        _send_simple_slow_command(ser, "CTS1+reboot()!", delay=5)  # Reset configs.
        # Set the system time for ease of use later.
        _send_simple_slow_command(ser, f"CTS1+set_system_time({int(time.time() * 1000)})!")

    if failed_files:
        logger.error(f"{len(failed_files)} of {len(files)} files failed: {failed_files}")
    return not failed_files


def main():
    parser = argparse.ArgumentParser(
        description="Send files over UART using CTS1+bulkup64 messages"
    )
    parser.add_argument(
        "files",
        type=Path,
        nargs="+",
        help="Path(s) of file(s) to send",
    )
    parser.add_argument(
        "-p",
        "--port",
        required=True,
        help="UART port (e.g. /dev/ttyUSB0 or COM3)",
    )
    parser.add_argument(
        "-o",
        "--output-file",
        type=str,
        nargs="+",
        help="Destination path(s) on satellite filesystem, one per file (default: file names).",
    )
    parser.add_argument(
        "--baudrate",
        type=int,
        default=115200,
        help="UART baudrate (default: 115200)",
    )
    parser.add_argument(
        "--chunk-size",
        type=int,
        default=168,
        help="Chunk size in bytes before base64 encoding (default: 168). Best if divisible by 3 (and by power of 2).",
    )
    parser.add_argument(
        "--ack-timeout",
        type=float,
        default=15,
        help="Max seconds to wait for each chunk's ACK (default: 15)",
    )

    args = parser.parse_args()

    output_files = args.output_file or [path.name for path in args.files]
    if len(output_files) != len(args.files):
        parser.error(f"Got {len(args.files)} files but {len(output_files)} output paths.")
    if len(set(output_files)) != len(output_files):
        parser.error("Output paths must be unique.")

    for path in args.files:
        if not path.is_file():
            logger.error(f"File not found: {path}")
            sys.exit(1)

    success = send_files_over_uart(
        list(zip(args.files, output_files)),
        uart_port=args.port,
        baudrate=int(args.baudrate),
        chunk_size=int(args.chunk_size),
        ack_timeout=float(args.ack_timeout),
    )
    sys.exit(0 if success else 1)


if __name__ == "__main__":
    main()
