"""Bulk downlink a file from a local devkit with telecommands. Companion to bulk_uplink_to_devkit.py.

Run with:

```bash
uv run misc_tools/bulk_downlink_from_devkit.py firmware.bin -o ./firmware_copy.bin --port <uart_port>
```

How it works: the firmware logs each radio packet to the UART as hex, so this works without a radio.
Any missing packets are requested again. Then, the file is checked against SHA256 hashes from the
devkit. The devkit is rebooted at the end, to reset its configuration.
"""

# /// script
# dependencies = [
#   "loguru",
#   "pyserial",
#   "tqdm",
# ]
# ///

import argparse
import hashlib
import re
import sys
import time
from pathlib import Path

import serial
from bulk_uplink_to_devkit import _send_simple_slow_command
from loguru import logger
from tqdm import tqdm

# Firmware limit per `comms_bulk_file_downlink_start` command.
MAX_BYTES_PER_REQUEST = 1_000_000

# The firmware can only start ~40 bulk downlinks per boot.
# See: https://github.com/CalgaryToSpace/CTS-SAT-1-OBC-Firmware/issues/653
MAX_REQUESTS = 35

# Request missing parts together if they're closer than this, because each request takes a few seconds.
MERGE_GAPS_WITHIN_BYTES = 5_000

# Assume that the rest of a request was lost after this long without a packet.
IDLE_TIMEOUT_SEC = 3.0

# The firmware doesn't pet the watchdog while hashing, so large files must be hashed in parts.
HASH_CHUNK_BYTES = 100_000

HEX_LOG_LINE = re.compile(rb"AX100 Down \[ANT\d\] \((\d+)B, hex\): ((?:[0-9A-F]{2} )+)")
BULK_PACKET_PREFIX = bytes.fromhex("C2A28A00 10")  # CSP header, then the packet type.
BULK_PACKET_HEADER_LEN = len(BULK_PACKET_PREFIX) + 4  # Then, the file offset (uint32).


def parse_bulk_packet(line: bytes) -> tuple[int, bytes] | None:
    """Get the (file offset, data) from a UART line, or None if it isn't an intact bulk packet."""
    match = HEX_LOG_LINE.search(line)
    if match is None:
        return None
    packet = bytes.fromhex(match.group(2).decode())
    if len(packet) != int(match.group(1)):
        logger.warning("Ignoring a packet with missing characters.")
        return None
    if not packet.startswith(BULK_PACKET_PREFIX) or len(packet) <= BULK_PACKET_HEADER_LEN:
        return None
    offset = int.from_bytes(packet[len(BULK_PACKET_PREFIX) : BULK_PACKET_HEADER_LEN], "little")
    return offset, packet[BULK_PACKET_HEADER_LEN:]


def find_next_request(is_received: bytearray) -> tuple[int, int] | None:
    """Get the (start, end) of the first missing part of the file, or None if nothing is missing."""
    start = is_received.find(0)
    if start == -1:
        return None

    gap_start = start
    while True:
        end = is_received.find(1, gap_start)
        if end == -1:
            end = len(is_received)
        gap_start = is_received.find(0, end)
        if gap_start == -1 or gap_start - end > MERGE_GAPS_WITHIN_BYTES:
            return start, min(end, start + MAX_BYTES_PER_REQUEST)


def get_hash_and_file_size(
    ser: serial.Serial, file_path: str, offset: int, length: int
) -> tuple[str, int]:
    """Get the (SHA256 of part of a file, size of the whole file) from the devkit."""
    ser.reset_input_buffer()
    command = f"CTS1+fs_read_file_sha256_hash_json({file_path},{offset},{length})!"
    logger.debug(f"Sending: {command}")
    ser.write(command.encode("ascii"))

    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        line = ser.read_until(b"\n").decode("ascii", errors="ignore").strip()
        match = re.search(r'"sha256":"([0-9A-Fa-f]{64})".*"file_size": ?(\d+)', line)
        if match:
            return match.group(1).lower(), int(match.group(2))
        if line.startswith("Error "):
            raise RuntimeError(f"Can't read '{file_path}' on the devkit: {line}")
    raise RuntimeError("No response to the hash command. Is the devkit connected and running?")


def receive_request(
    ser: serial.Serial,
    start: int,
    end: int,
    file_data: bytearray,
    is_received: bytearray,
    progress_bar: tqdm,
) -> None:
    """Receive packets until the end of the request, or until they stop arriving."""
    last_packet_time = time.monotonic()
    while time.monotonic() - last_packet_time < IDLE_TIMEOUT_SEC:
        line = ser.read_until(b"\n")
        if b"Downlink start failed" in line:
            raise RuntimeError(line.decode("ascii", errors="ignore").strip())

        packet = parse_bulk_packet(line)
        if packet is None:
            continue
        offset, data = packet
        packet_end = offset + len(data)
        if packet_end > len(file_data):
            logger.warning(f"Ignoring a packet past the end of the file (offset={offset}).")
            continue

        last_packet_time = time.monotonic()
        progress_bar.update(is_received.count(0, offset, packet_end))
        file_data[offset:packet_end] = data
        is_received[offset:packet_end] = b"\x01" * len(data)
        if packet_end == end:
            return
    logger.warning(f"Packets stopped before the end of the request ({start} to {end}).")


def downlink_file(ser: serial.Serial, file_path: str, *, delay_ms: int) -> tuple[bytes, bool]:
    """Downlink a file. Returns its data (with zeros for any missing parts), and whether it's valid."""
    _, file_size = get_hash_and_file_size(ser, file_path, 0, 1)
    logger.info(f"File size on devkit: {file_size:,} bytes")

    # Stop everything else from using the UART. Packets are lost if they're logged at the same time.
    for command in (
        "log_set_sink_enabled_state(4,0)",  # Disable UART.
        "config_set_int_var(TASK_heartbeat_period_ms,0)",
        "config_set_int_var(COMMS_beacon_interval_ms,86400000)",
        "config_set_int_var(AX100_enable_downlink_inhibited_uart_logs,0)",
        f"config_set_int_var(COMMS_bulk_downlink_delay_per_packet_ms,{delay_ms})",
        "config_set_int_var(AX100_enable_downlink_uart_logs,1)",  # Log each packet.
    ):
        _send_simple_slow_command(ser, f"CTS1+{command}!")

    file_data = bytearray(file_size)
    is_received = bytearray(file_size)  # 1 for each byte which has been received.
    request_count = 0
    with tqdm(total=file_size, unit="B", unit_scale=True) as progress_bar:
        while (request := find_next_request(is_received)) and request_count < MAX_REQUESTS:
            start, end = request
            command = f"CTS1+comms_bulk_file_downlink_start({file_path},{start},{end - start})!"
            logger.debug(f"Sending: {command}")
            ser.write(command.encode("ascii"))
            receive_request(ser, start, end, file_data, is_received, progress_bar)
            request_count += 1

    missing_bytes = is_received.count(0)
    if missing_bytes > 0:
        logger.error(f"{missing_bytes:,} bytes are still missing after {request_count} requests.")
        return bytes(file_data), False
    logger.info(f"Received the whole file, in {request_count} request(s). Checking hashes.")

    is_valid = True
    for offset in range(0, file_size, HASH_CHUNK_BYTES):
        chunk = file_data[offset : offset + HASH_CHUNK_BYTES]
        hash_on_devkit, _ = get_hash_and_file_size(ser, file_path, offset, len(chunk))
        if hash_on_devkit != hashlib.sha256(chunk).hexdigest():
            logger.error(f"SHA256 mismatch in bytes {offset} to {offset + len(chunk)}.")
            is_valid = False
    return bytes(file_data), is_valid


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Downlink a file over UART using CTS1+comms_bulk_file_downlink_start"
    )
    parser.add_argument(
        "file",
        type=str,
        help="Path of the file on the satellite filesystem",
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
        type=Path,
        help="Where to save the file. Must not exist yet. Default: same filename, in this folder.",
    )
    parser.add_argument(
        "--baudrate",
        type=int,
        default=115200,
        help="UART baudrate (default: 115200)",
    )
    parser.add_argument(
        "--delay-ms",
        type=int,
        default=10,
        help="Delay between packets, in milliseconds (default: 10). Increase if packets are lost.",
    )
    args = parser.parse_args()

    output_path: Path = args.output_file or Path(Path(args.file).name)
    if output_path.exists():
        logger.error(f"Output file already exists: {output_path}")
        sys.exit(1)

    with serial.Serial(port=args.port, baudrate=args.baudrate, timeout=1, write_timeout=1) as ser:
        logger.info(f"Opened UART {args.port} @ {args.baudrate} baud")
        time.sleep(1)
        try:
            file_data, is_valid = downlink_file(ser, args.file, delay_ms=args.delay_ms)
        except RuntimeError as e:
            logger.error(e)
            sys.exit(1)
        finally:
            _send_simple_slow_command(ser, "CTS1+reboot()!", delay=5)  # Reset configs.
            # Set the system time for ease of use later.
            _send_simple_slow_command(ser, f"CTS1+set_system_time({int(time.time() * 1000)})!")

    if not is_valid:
        output_path = output_path.with_name(output_path.name + ".partial")
        output_path.write_bytes(file_data)
        logger.error(f"The downlinked file is NOT valid. Saved to: {output_path}")
        sys.exit(1)

    output_path.write_bytes(file_data)
    logger.info(f"SHA256 hash of the whole file: {hashlib.sha256(file_data).hexdigest()}")
    logger.success(f"SHA256 hashes match the devkit. Saved to: {output_path}")


if __name__ == "__main__":
    main()
