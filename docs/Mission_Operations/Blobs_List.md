# Blobs List

## Background

Blobs are small executable payloads (generally 100-5000 bytes), which are programmed in C code, compiled using special techniques, and uplinked to the satellite.

Blobs are used to overcome bugs and add functionality beyond FrontierSat's core firmware when launched.

Running a blob is effectively the same as running a single built-in telecommand, though some blobs are self-rescheduling (and thus run on repeat many times).

Blobs are executed using the `CTS1+exec_blob_from_fs(blob_file,0,arguments_passed_to_blob)` core telecommand. The `0` argument is insignificant in normal use, and should just be 0.

The following is the list of blobs which are ready-to-use on FrontierSat.

## Table of Contents

- [`blobs/hello_world_v1.blob`](#blobshello_world_v1blob)
- [`blobs/copy_file_v1.blob`](#blobscopy_file_v1blob)
- [`blobs/bulk_downlink_start_v{2,3}.blob`](#blobsbulk_downlink_start_v23blob)
- [`blobs/extended_beacon_v{2,3,4,5,6}.blob`](#blobsextended_beacon_v23456blob)
- [`blobs/adcs_get_latest_sd_file_v{1,2}.blob`](#blobsadcs_get_latest_sd_file_v12blob)
- [`blobs/gnss_bestxyzb_ring_v1.blob`](#blobsgnss_bestxyzb_ring_v1blob)
- [`blobs/gnss_bestxyzb_ring_v2.blob` and `blobs/gnss_bestxyzb_ring_v3-dev.blob`](#blobsgnss_bestxyzb_ring_v2blob-and-blobsgnss_bestxyzb_ring_v3-devblob)
- [`blobs/get_file_map_v1.blob`](#blobsget_file_map_v1blob)
- [`blobs/zip_folder_v1.blob`](#blobszip_folder_v1blob)
- [`blobs/get_stored_beacons_v1.blob`](#blobsget_stored_beacons_v1blob)
- [`blobs/recover_i2c_v1.blob`](#blobsrecover_i2c_v1blob)
- [`blobs/force_eps_watchdog_reset_v1.blob`](#blobsforce_eps_watchdog_reset_v1blob)
- [`blobs/enable_ax100_uart_fifo_v1.blob`](#blobsenable_ax100_uart_fifo_v1blob)
- [`blobs/patch_lfs_drivers_v1.blob`](#blobspatch_lfs_drivers_v1blob)
- [`blobs/analyze_mpi_data_v{1,2}.blob`](#blobsanalyze_mpi_data_v12blob)
- [`blobs/adcs_tweak_config_v1.blob`](#blobsadcs_tweak_config_v1blob)
- [`blobs/camera_capture_v3.blob`](#blobscamera_capture_v3blob)

## `blobs/hello_world_v1.blob`

Basic, tiny proof-of-concept blob which simply prints back `Hello world from blob`.

This function takes no arguments.

### Example Usage

```
CTS1+exec_blob_from_fs(blobs/hello_world_v1.blob,0,any_value_here)!
```

## `blobs/copy_file_v1.blob`

Blob for copying part of a file into a new file.

The use case for this blob isn't necessarily too large, but it may be useful if we, at some point, want to save space on the filesystem on only keep a small portion of a file available.

### Description

```c
// This is a blob (executable) that will copy a file from one LittleFS file to another.
// It is similar to the "dd" command on unix.
//
// Args Format: <in_path>;<out_path>;<start_offset>;<byte_count>
// The start_offset and byte_count can both be zero to copy the whole file.
```

### Example Usage

The following example copies bytes 100 to 250 (length: 150 bytes) from an MPI data file into a new file.

Take note of the blob arguments being separated by semicolons (`;`) instead of commas.

```
CTS1+exec_blob_from_fs(blobs/copy_file_v1.blob,0,mpi_data/2026-07-01_mpi.dat;mpi_data/2026-07-01_mpi_smaller_output.dat;100;150)!
```

## `blobs/bulk_downlink_start_v{2,3}.blob`

Blob to replace the [buggy](https://github.com/CalgaryToSpace/CTS-SAT-1-OBC-Firmware/issues/653) `CTS1+comms_bulk_file_downlink_start(<filename>,<start>,<length>)!` command ("v1").

The blob also calculates checksums and downlinks the filename, aiding in file reassembly.

### Description

This blob is nearly a drop-in replacement for the `bulk_file_downlink_start` telecommand:

```c
// This is a blob (executable) that replaces the "CTS1+bulk_file_downlink_start" command.
//
// Motivation: The existing FrontierSat bulk file downlink system contains a bug where you can only
// use it 40 times before the satellite needs a reboot to continue using the filesystem.
// This blob is a workaround to fix that bug/limitation.
//
// Full description of bug: https://github.com/CalgaryToSpace/CTS-SAT-1-OBC-Firmware/issues/653
//
// Args Format: <file_path_to_read>;<start_offset>;<byte_count>
// The start_offset and byte_count can both be zero to downlink up to 1 MB.
//
// Usage Example:
// After uplinking the blob as "blobs/bulk_downlink_start_v3.blob", run:
// CTS1+exec_blob_from_fs(blobs/bulk_downlink_start_v3.blob,0,your_file.run;0;0)!
```

This blob contains the following benefits above the existing `comms_bulk_file_downlink_start` telecommand:
1. This blob's telecommand response string now includes the filename, file size, and checksums of the downlinked bytes, making it simpler to correlate bulk downlink data with the file it came from, especially when scheduled.
2. Bug is fixed - downlink as many files as many times as you want!

### Notes

1. The checksums cover exactly the bytes being downlinked: `length` is `byte_count` (or 1 MB if `byte_count` is 0 or over 1 MB), limited to the rest of the file after `offset`.
2. The prefix tells you what the checksums cover: `file_` means the downlink is the whole file; `chunk_` means it's only part of the file (bytes `offset` to `offset + length`).
3. The CRC16 is the same algorithm as the ADCS file CRC16 (ADCS Firmware ICD `CRC_Calc()`), and the same as in `get_file_map_v1`.

### Example Usage

Assume there exists a file `adcs_data/your_file.run` which you want to bulk downlink.

```
# Previously, you would have ran:
CTS1+comms_bulk_file_downlink_start(adcs_data/your_file.run,0,0)@tsexec=123456@tssent=789!

# Instead though, now you'll run:
CTS1+exec_blob_from_fs(blobs/bulk_downlink_start_v3.blob,0,adcs_data/your_file.run;0;0)@tsexec=123456@tssent=789!
```

### Response Format (v3+)

```json
{"action":"bulk_downlink_start_v3","file":"<path>","file_size":1234,"offset":0,"length":1234,
  "file_sha256":"<hex>","file_crc16":"0xabcd"}
```

The checksums cover exactly the downlinked bytes (`offset` to `offset + length`). The fields are
"file_sha256"/"file_crc16" when that's the whole file, or "chunk_sha256"/"chunk_crc16" otherwise
(non-zero offset, a smaller byte_count, or a file over 1 MB). `file_size` is always the full size.

### Versions

* v2
    * Response had a single `sha256` field. With `byte_count=0`, it hashed the whole file even though the downlink is limited to 1 MB, so the hash didn't match the downlinked data for files over 1 MB, and large files could trigger a watchdog reset.
    * The reported `length` was wrong when `start_offset` was non-zero.
* v3
    * Checksums cover exactly the downlinked bytes, as `file_sha256`/`file_crc16` or `chunk_sha256`/`chunk_crc16`.
    * Added the CRC16 field.
    * `action` is now `bulk_downlink_start_v3` (was `bulk_downlink_start_blob`).
    * Feature: Better error codes/names via an error enum.

## `blobs/extended_beacon_v{2,3,4,5,6}.blob`

### Description

Running this blob triggers the extended beacon.

```c
// This is a blob (executable) that emits extended beacons with many extra peripheral fields.
//
// Motivation: The existing FrontierSat beacon is great, but lacks certain data (e.g., ADCS data
// and per-channel EPS data especially).
// This blob is a new feature that allows for sending additional data in the beacon packets.
//
// Since v5, every beacon is also stored into a ring of files in LittleFS, and each run downlinks
// a randomly-selected consecutive run of stored (historical) beacons.
// This lets the ground slowly reconstruct the full beacon history (including the parts
// of the orbit with no ground station coverage) over many random SatNOGS passes.
//
// Args Format: <repeat_interval_ms>[;<history_count>][;kwarg1=val;kwarg2=val]
// - repeat_interval_ms: 0 to run only once, or any positive number to run repeatedly at that
//   specified interval (clamped to a minimum of 2500ms).
// - history_count: Optional (default 0). Number of consecutive historical beacons to downlink per
//   run, after the live beacon (clamped to a maximum of 50). Fewer are sent if the randomly-chosen
//   start lands near the end of the chosen ring file. More are sent if the run reaches a beacon
//   stored while the MPI was sensing (see note 14).
// Supported kwargs:
// - mpi_interval_ms: Repeat interval while the MPI is in active (sensing) mode (default 1500,
//   clamped to a minimum of 1000). Only used if shorter than repeat_interval_ms. See note 13.
// - mpi_history_count: Length a history run is extended to once it reaches a beacon stored while
//   the MPI was sensing (default 30, clamped to a maximum of 50). See note 14.
//
// Usage Example:
// After uplinking the blob as "blobs/extended_beacon_v7.blob", run:
// CTS1+exec_blob_from_fs(blobs/extended_beacon_v7.blob,0,9000;5)!
// With a 9 second interval, ~8h of beacons are kept in the ring buffer.
```

### Notes

1. Always use "0" as the second argument (i.e., always run with malloc).
2. If the ADCS fails to respond to the OBC, this blob hits the watchdog and crashes because
    the ADCS communications each take about 3.5 seconds to time out. Thus, this blob cannot be
    tested on a dev kit, and must be tested on the flatsat with the ADCS engg model computer.
3. This blob re-schedules itself at the specified interval. Each new scheduled telecommand gets
    a tssent value of `<interval_ms>` after the beacon is sent.
4. A run does NOT reschedule itself if another pending run of this blob family (any file named
    `extended_beacon_v*`, so any version, with any args) is due within the next `2*<interval_ms>`; that upcoming run takes over instead. Pending runs
    further out are left alone, so several reconfigurations can be scheduled ahead of time, and
    each hands off to the next. Caveat: re-running this blob immediately while it's already
    repeating does NOT replace the running chain (the new run yields to the chain's next rerun).
    To change settings immediately, first `CTS1+agenda_delete_by_name(exec_blob_from_fs)`.
5. To stop the recurring rescheduling of this blob after starting it, you can use reboot, or
    use `CTS1+agenda_delete_by_name(exec_blob_from_fs)`, or `CTS1+agenda_delete_all()`, or
    schedule a `CTS1+exec_blob_from_fs(blobs/extended_beacon_v7.blob,0,0)!` (run-once mode,
    which doesn't reschedule) for when you want the chain to end.
6. (v5+) The beacon is always sent first. Storage and history downlink problems (e.g., filesystem
    not mounted) never prevent the live beacon from being sent, nor the blob from rescheduling.
7. (v5+) While the MPI is in active (sensing) mode, the live beacon is still sent and stored, but
    no historical beacons are downlinked that run.
8. (v5+) Nothing historical is downlinked until the first ring file fills
    (`BEACON_RING_RECORDS_PER_FILE` = 180 beacons), because the file being written is never downlinked.
9. (v5+) Historical beacons are sent with the same packet type, but with version string ` S7\0`
    (instead of ` X7\0`). (v6 used ` S6\0` and ` X6\0`; v5 used ` S5\0` and ` X5\0`.)
    v7 keeps (and downlinks) the ring stored by v6, re-tagging those records as ` S6\0`.
10. (v5+) Beacons are stored in LittleFS under `beacon_ring/`, as a ring of `BEACON_RING_FILE_COUNT` = 20 files
    (`beacon_ring/r0.bin` .. `beacon_ring/r19.bin`), each holding `BEACON_RING_RECORDS_PER_FILE` = 180
    fixed-size records (one raw 198-byte beacon each). When the current file fills, the blob advances to
    the next; after the last one it wraps back to `r0` and truncates it, evicting the oldest data.
11. (v5+) Any reboot (software reboot, watchdog reset, or power cycle), an unmounted filesystem,
    or a filesystem remount/reformat resets the in-RAM ring state. Software reboots are detected
    with a heap canary. (v6+) The ring is then recovered from the filesystem (via
    `beacon_ring/cursor.bin`), so stored history survives reboots. The file being written at the
    reboot is restarted (its records are lost). If anything about the stored files looks wrong,
    they're all discarded, and the ring starts fresh at `r0` with no history available.
12. (v6+) No-uplink safety watchdog using EPS reset: once time since the last uplink exceeds
    `STM32_system_reset_no_uplink_interval_sec` minus 5 minutes, each run (after sending and storing the
    beacon) commits the ring file and sends `EPS_CMD_system_reset()`, power-cycling the whole satellite
    before the firmware's native OBC-only reboot would fire. Cannot be disabled: if that config is 0
    (or <= 5 min), every run resets immediately.
13. (v6+) MPI fast mode: while the MPI is in active (sensing) mode, the blob reschedules itself
    every `mpi_interval_ms` (default 1500 ms) instead, so beacons are stored to the ring faster.
    The live beacon is NOT downlinked on every fast run: only once roughly every
    `<repeat_interval_ms>` (to keep the radio quiet for the MPI, and leave room for uplinks).
    Note: the ring holds 3600 beacons, so at 1.5 s it only spans 90 minutes of MPI operation.
14. (v6+) If a history run reaches a stored beacon with `mpi_rx_mode_enum` = sensing, the run is
    extended to `mpi_history_count` beacons total (default 30), or the end of that
    ring file if sooner, even past `history_count`.
    This prioritizes downlinking the beacons stored while the MPI was active.

### Example Usage

To start the extended beacon, repeating every 9 seconds, also sending 5 historical beacons per run
(with a 9 second interval, ~8h of beacons are kept in the ring buffer), run:

```
CTS1+exec_blob_from_fs(blobs/extended_beacon_v7.blob,0,9000;5)!
```

To store beacons every 2 seconds (instead of the default 1.5 s) while the MPI is sensing:

```
CTS1+exec_blob_from_fs(blobs/extended_beacon_v7.blob,0,9000;5;mpi_interval_ms=2000)!
```

### Versions

* v2
    * Worked well. First extended blob.
    * Has version string ` X2\0`
    * Has packet ID `COMMS_PACKET_TYPE_BEACON_EXTENDED = 0x20`
* v3
    * Tiny upgrade to v2. No changes to the format.
    * Has version string ` X3\0`
    * Has packet ID `COMMS_PACKET_TYPE_BEACON_EXTENDED = 0x20`
    * Change 1: Disable the log message with the args_str. Changed to log level DEBUG.
    * Change 2: Don't increment the `total_tcmd_queued_count` counter (which is downlinked in all beacon packets) when enqueing the blob to re-run.
* v4
    * Tiny upgrade to v3. No changes to the format.
    * Has version string ` X4\0`
    * Has packet ID `COMMS_PACKET_TYPE_BEACON_EXTENDED = 0x20`
    * Change 1 (fix): MPI temperature fetching now supports negative Celsius temperatures.
    * Change 2: Prevent bouncing in the `pending_queued_tcmd_count` field between extended and basic beacons.
    * Improvement: Use error enum for error reporting.
* v5
    * Significant upgrade from v4. New fields added, and new ring buffer storage added.
    * Has version string ` X5\0` (live beacons), and ` S5\0` (ring-stored beacons, when downlinked as history).
    * Has packet ID `COMMS_PACKET_TYPE_BEACON_EXTENDED_V5PLUS = 0x21` (both live and historical beacons).
    * Format changes:
        1. The friendly message is removed. Its 42-byte slot now holds the new v5 fields.
        2. New fields, in order: `distinct_tcmds_pending`, `duration_since_last_time_sync_sec`, `adcs_wheel_speed_{x,y,z}_rpm`,
      `adcs_pointing_error_cdeg`, `adcs_innovation_vector_{x,y,z}_en4`,
      `adcs_estimated_gyro_bias_{x,y,z}_mdeg_per_sec`, `gnss_power_consumed_cW`,
      `adcs_total_power_consumed_cW`, `eps_pcu_ch4_{volt_in,curr_in,curr_ou}_mppt_{units}`,
      `bulk_downlink_file_path_sha256_prefix[3]`, `reserved_v5[7]`.
    * New: Stores every beacon into a LittleFS ring (`beacon_ring/`), and downlinks a random
      consecutive run of `history_count` stored beacons per run.
    * New optional second arg: `history_count`. Fully backwards-compatible with v4's args.
    * Change: `mpi_last_temperature_C` is only reported as a valid value if the most recent MPI data
      was received within the last 30 minutes. Otherwise, it's reported as `-97` (stale).
    * Change: The summed solar panel power fields (`eps_total_pcu_power_*`, `eps_total_avg_pcu_power_*`)
      are summed over all 5 conditioning chains from the PIU housekeeping (0xA2/0xA4), instead of only
      CC1-CC4 from the PCU housekeeping (0x72/0x74).
    * Change: The battery fields (voltage, percent, temperatures, pack status, avg net power) and the
      PDU fields (enabled channels, avg power distributed, GNSS power) also come from the PIU
      housekeeping (0xA2/0xA4), instead of the PBU (0x62/0x64) and PDU (0x54) housekeeping.
      Fewer EPS transactions.
* v6
    * No changes to the packet format or packet ID, other than the version string.
    * Has version string ` X6\0` (live beacons), and ` S6\0` (ring-stored beacons, when downlinked as history).
    * Change: No longer cancels other pending runs of this blob. Instead, it doesn't reschedule
      itself if another run of any `extended_beacon_v*` blob is due within `2*<interval_ms>`, so
      future reconfigurations (or upgrades to later versions) can be scheduled with `@tsexec`.
    * Change: Stored beacon history survives reboots. The write cursor is saved to
      `beacon_ring/cursor.bin` each time a ring file is started, and restored after a reboot if it
      and the stored files pass validation (otherwise the ring starts fresh, as before).
    * New: MPI fast mode (enabled by default). While the MPI is sensing, beacons are stored every `mpi_interval_ms`
      (new kwarg, default 1500 ms), with the live beacon still sent at about the normal interval.
    * New: History during MPI recordings is prioritized and downlinked extra in longer chains of history (beyond `history_count` argument).
* v7
    * No changes to the packet format or packet ID, other than the version string.
    * Has version string ` X7\0` (live beacons), and ` S7\0` (ring-stored beacons, when downlinked as history).
    * Change: Accepts the ring stored by v6 (` X6\0` records), so history survives the upgrade. Those
      records are downlinked as ` S6\0`.
    * New: Each run first checks I2C1 for a stuck peripheral, and resets the STM32's I2C1 peripheral if so
      (same as `recover_i2c_v1`'s peripheral reset, without the bus-clear bit-banging). The repair count
      (since cold-init) is in the response as `i2c1_repairs=N`.
    * New: `mpi_history_count` kwarg sets how far a history run is extended once it reaches an MPI-sensing
      beacon. Default lowered from 50 to 30 (max 50). The AX100 downlink queue depth seems to be ~20 packets.

## `blobs/adcs_get_latest_sd_file_v{1,2}.blob`

Running this blobs transfers a file from the ADCS SD card into the LFS `ADCS/` folder, and then bulk downlinks it.

```c
// This is a blob (executable) that will nearly double the rate of ADCS commissioning.
//
// Motivation: Each ADCS commissioning step requires collecting data into an SD file, downlinking
// the list of files, selecting the right file (by its checksum), and then bulk downlinking it. It
// requires two uplink overpasses to get the file. This blob makes it so a single commissioning
// step requires only one uplink overpass to fetch the file.
//
// Args Format: 0 (placeholder, not used)
```

### Description of Blob (Steps)

1. Sets the ADCS SD logging config to stop primary logging (in case it wasn't stopped yet).
2. Walks the ADCS SD card's file list, keeping the pointer at the last (highest-index) entry.
3. Checks if that file is already downloaded/transfered into the `ADCS/` directory. If it is
    not yet downloaded, it downloads it from SD card into LittleFS. Otherwise, it does nothing.
4. Starts the bulk downlink process to download the file.
5. Sends a telecommand response with the file name, size, SHA256 hash, crc16, and file date.

### Notes

1. You should stop the ADCS SD logging before running this command.

### Example Usage

To transfer and downlink the latest file on the ADCS SD card, run:

```
CTS1+exec_blob_from_fs(blobs/adcs_get_latest_sd_file_v2.blob,0,0)!
```

### Versions

* v1
    * Generally worked well. Huge improvement. Had some bugs though.
    * Only reliable on SD cards with roughly 32 or fewer files. Beyond that, the OBC would reboot
        partway through the command.
    * Sometimes downlinked a file other than the latest one, or reported an empty file list, even
        when the file you wanted was there. Re-running it would often pick a different file.
* v2
    * Same arguments and same response format as v1. Use it exactly the same way.
    * Improvement: Handles way more files on the ADCS SD card (>100, probably). Runs way faster.
    * Fix: Always downlinks the newest/latest file, or fails outright. Never downlinks older files.
    * Feature: Response JSON adds `datetime` (the file's timestamp, from the ADCS).
    * Feature: Better error codes/names via an error enum.
    * Fix: No longer pets the watchdog too soon after the firmware's own pets during the file
        transfer, which tripped the IWDG's window (low-side) and rebooted the OBC.
    * Fix: A file that's already in `ADCS/` is only reused if its size matches the size the ADCS
        reports; a partial file left by an interrupted run is re-transferred instead of downlinked.

## `blobs/gnss_bestxyzb_ring_v1.blob`

* Available since: 2026-08-13
* Entirely superseded by `blobs/gnss_bestxyzb_ring_v2.blob`, which contains a very-different implementation.

<details>

### Description

```c
// This is a blob (executable) that periodically requests a "log bestxyzb once" sample from the
// GNSS receiver, stores it into a persistent fixed-size in-memory ring buffer, downlinks
// some random samples from that buffer on every run, and schedules itself for the next run.
//
// Motivation: Collect a rolling history of GNSS position/velocity samples in RAM, and slowly send
// it down to the ground over many passes via random sampling, without needing a dedicated file.
//
// Args Format: <repeat_interval_ms>;<downlink_n>
// - repeat_interval_ms: 0 to run only once, or any positive number to run repeatedly at that
//   interval (clamped to a minimum of 1100ms).
// - downlink_n: Number of randomly-selected samples to downlink from the ring buffer.
```


### Example Usage

After uplinking the blob as "blobs/gnss_bestxyzb_ring_v1.blob", run:

```
CTS1+eps_set_channel_enabled(gnss,1)!
CTS1+exec_blob_from_fs(blobs/gnss_bestxyzb_ring_v1.blob,0,9000;5)!
```

### Notes

1. Always use "0" as the second argument to exec_blob_from_fs (i.e., always run with malloc).
2. This blob re-schedules itself at the specified interval, same mechanism/caveats as the
   extended beacon blob (re-uplinking cancels any previously-scheduled rerun of this blob).
3. SAFETY FEATURE: On each run, this blob checks whether the GNSS EPS power channel
   (EPS_CHANNEL_3V3_GNSS) is enabled. If the GNSS power is disabled (e.g., EPS safety mode,
   forgot to enable it before, or intentionally disabled it), this blob ends and does not
   reschedule itself.
4. If a GNSS query fails for any reason, this run skips storing a new sample but still
   downlinks existing samples and reschedules normally, so transient GNSS comms errors
   "self-heal" on the next run.
5. If GNSS firehose mode is activated, this blob skips collecting data samples while firehose
   mode is active, but will resume after firehose mode is disabled.
6. The ring buffer's contents may be retained between software reboots, watchdog resets, etc.

</details>

## `blobs/gnss_bestxyzb_ring_v2.blob` and `blobs/gnss_bestxyzb_ring_v3-dev.blob`

* v2 available since: 2026-09-20
* Supersedes: `blobs/gnss_bestxyzb_ring_v1.blob`
* v3-dev changes (vs. v2):
    * No longer cancels other pending runs of this blob. Instead, it doesn't reschedule itself if
      another run of any `gnss_bestxyzb_ring_v*` blob is due within `2*<repeat_interval_ms>`, so
      future reconfigurations (or upgrades to later versions) can be scheduled with `@tsexec`.
    * `STOP` no longer cancels other pending runs; it just turns the GNSS off, resets the ring,
      and doesn't reschedule.

### High-Level Overview

1. Collect a long rolling history of GNSS position/velocity fixes.
2. Collect GNSS history during MPI operations (with the `TRACK_MPI` flag).
3. Duty-cycle the GNSS receiver so it only draws power when the satellite can afford it.
4. Slowly send that history to the ground over many random SatNOGS passes via random sampling.
5. When the GNSS is active, set the OBC, EPS, and ADCS time based on the GNSS time.


### Description

```c
// This is a blob (executable) that manages the GNSS receiver's power channel based on available
// power/sun, periodically samples "log bestxyzb once" from the GNSS receiver, stores the fixes
// into a ring of files in the LittleFS filesystem, periodically syncs the OBC clock to GNSS time
// (and pushes that time out to the EPS and the ADCS),
// downlinks a randomly-selected consecutive run of stored samples on every run, and schedules
// itself for the next run.
//
// Args Format: <repeat_interval_ms>;<downlink_n>[;<flag1|flag2|...>]
// - repeat_interval_ms: Interval at which the blob re-runs itself. Anything below 1100ms
//   (including 0) is clamped up to 1100ms.
// - downlink_n: Number of ADDITIONAL consecutive samples to downlink after the randomly-selected
//   starting sample. So a total of (1 + downlink_n) packets are sent per run, fewer if the
//   randomly-chosen start lands near the end of the chosen file.
// - flags: Optional. Vertical-bar-separated keywords, matched case-insensitively:
//     STOP       Don't reschedule, turn the GNSS channel off (unless NO_EPS_CTRL), reset the
//                ring, and exit.
//     FAKE       Local/bench test mode: never touch the GNSS UART, never run the power policy
//                or a time sync, and synthesize samples from the hardware RNG instead. Everything
//                else (LittleFS storage, downlink, rescheduling) behaves normally.
//     TRACK_MPI  Additionally force the GNSS on whenever the MPI is in active (sensing) mode,
//                regardless of sun/voltage -- except that the 14V hard floor still wins.
//                This flag only governs powering the GNSS *on*. Downlink is suppressed during
//                MPI activity either way.
//     NO_EPS_CTRL  Never command the EPS channel on or off; just sample if the channel happens to
//                already be on. For bench use and for handing power control back to EPS telecommands.
//                The EPS is still queried every run (PDU housekeeping, for the channel state), and
//                the EPS clock is still set on every time sync.
//     GOOD_ONLY  Only store good, non-empty fixes (see the note on fix filtering). Without it,
//                every BESTXYZB record the receiver returns is stored and downlinked.
```

### Power Policy

Evaluated fresh on every run, in this order; first match wins:

| # | Condition | Action |
|---|-----------|--------|
| 1 | battery < 14000mV | **OFF** (hard floor; overrides everything below) |
| 2 | `TRACK_MPI` set AND MPI is sensing | ON |
| 3 | battery >= 15000mV AND in sun | ON |
| 4 | eclipse OR battery < 14500mV | OFF |
| 5 | otherwise | keep current channel state (hysteresis) |

"In sun" means the sum of coarse sun sensors 1..6 is > 50. If the ADCS query fails, we
conservatively treat it as eclipse (except on the bench, where `RBF=BENCH` steamrolls).
Likewise, if the EPS query for the GNSS channel state fails, the GNSS is treated as off and not
sampled that run (on the bench, `RBF=BENCH` treats it as on).

Battery voltage comes from `OBC_read_vbat_with_adc_mV()`.

### Storage

Samples are stored in LittleFS under `gnss_ring/`, as a ring of 10 files (`gnss_ring/r0.bin` ..
`gnss_ring/r9.bin`), each holding up to 50 fixed-size 144-byte records. When the current file
fills, the blob advances to the next file index; after the last one it wraps back to index 0 and
truncates it, evicting the oldest data. By default, every BESTXYZB record the receiver returns is
stored. With the `GOOD_ONLY` flag, only good, non-empty fixes are stored (solution status must be
`SOL_COMPUTED`, position type must not be `NONE`, and the X/Y/Z position bytes must not be
all-zero).

### Example Usage

After uplinking the blob as "blobs/gnss_bestxyzb_ring_v3-dev.blob", run:

```
# Default:
CTS1+exec_blob_from_fs(blobs/gnss_bestxyzb_ring_v3-dev.blob,0,9000;5)!

# Also, log GNSS when the MPI is active:
CTS1+exec_blob_from_fs(blobs/gnss_bestxyzb_ring_v3-dev.blob,0,9000;5;TRACK_MPI)!

# Stop/disable this feature, and turn the GNSS off:
CTS1+exec_blob_from_fs(blobs/gnss_bestxyzb_ring_v3-dev.blob,0,0;0;STOP)!
```

### Notes
1. Always use "0" as the second argument to exec_blob_from_fs (i.e., always run with malloc).
2. This blob re-schedules itself at the specified interval, same mechanism/caveats as the
   extended beacon blob: it does NOT reschedule if another pending run of this blob family (any
   file named `gnss_bestxyzb_ring_v*`, so any version, with any args) is due within the next `2*<repeat_interval_ms>`, and lets that run take over. So several
   reconfigurations can be scheduled ahead of time. Re-running it immediately while it's already
   repeating does NOT replace the running chain; `agenda_delete_by_name` first. That includes
   STOP: it doesn't cancel other pending runs, so schedule it ahead (the chain hands off), or delete the
   chain first.
3. Unlike v1, this blob TURNS THE GNSS CHANNEL ON AND OFF ITSELF (see Power Policy below).
   It no longer dies when it finds the GNSS powered off -- that's now an expected state.
4. SAFETY: The GNSS is never powered on while the battery is below
   GNSS_POWER_HARD_FLOOR_MV (14000mV), and is actively turned off if the battery falls below
   that, regardless of MPI state or sun.
5. SAFETY: Any failure exit which results in non-rescheduling turns the GNSS channel off first,
   unless NO_EPS_CTRL is given.
6. If a GNSS query fails for any reason, this run skips storing a new sample but still
   downlinks existing samples and reschedules normally, so transient GNSS comms errors
   "self-heal" on the next run.
7. If GNSS firehose mode is activated, this blob skips collecting data samples (and time
   syncs) while firehose mode is active, but will resume after GNSS firehose mode is disabled.
8. Fix filtering: by default, every BESTXYZB record the receiver returns is stored and
   downlinked, including warm-up and no-solution records, so the ground sees exactly what the
   receiver reported. With GOOD_ONLY, only good, non-empty fixes are stored: the solution status
   must be SOL_COMPUTED, the position type must not be NONE, and the X/Y/Z position bytes must
   not be all-zero. The response's `bad_fixes` counter only counts records dropped by GOOD_ONLY.
9. While the MPI is in active (sensing) mode, this blob still samples and stores to disk, but
   sends NOTHING over the radio that run, so it doesn't compete with the science campaign.
   This applies whether or not the TRACK_MPI flag was passed.
10. Likewise, no GNSS time sync (OBC clock set) is performed while the MPI is in active
    (sensing) mode, even if one is due: stepping the clock mid-campaign could corrupt the
    timestamps on the science data. The sync stays due and happens on the first run after the
    MPI goes idle. Also not gated behind the TRACK_MPI flag.
11. The GNSS time sync executes when the GNSS is on and sampled, at most once every
    GNSS_TIME_SYNC_INTERVAL_MS (10 minutes).
    It's skipped in FAKE mode, in firehose mode, and while the MPI is active. Every
    successful sync is pushed onward to the EPS (EPS_set_eps_time_based_on_obc_time()) and to
    the ADCS (ADCS_synchronize_unix_time()), even under NO_EPS_CTRL.
12. On a STOP, reset, or serious anomaly, the blob's state is reset, and the collected samples
    are discarded.
13. Nothing is downlinked until the first ring file fills (GNSS_RING_RECORDS_PER_FILE stored
    fixes), because the file being written is never downlinked. Thus, after any reset,
    runs report "sent=0/0" until then.
14. A run that switches the GNSS channel on doesn't sample: the receiver gets
    GNSS_POWER_ON_SETTLE_MS (5s) to boot, and sampling starts on the next run. There's no
    warm-up wait if the channel was already on (e.g., switched on by the ground, or under NO_EPS_CTRL).
15. Return codes: SEND_PARTIAL_FAILURE and SEND_SKIPPED_MPI_ACTIVE are non-zero, but both mean
    the run completed and rescheduled itself as normal. They are not failures of the campaign.

## `blobs/get_file_map_v1.blob`

Blob to get a "map" of a file (hashes, null-byte ranges, and per-chunk CRC16s), to find which parts of a partially-downlinked or partially-uplinked file are wrong or empty.

### Description

```c
// Args Format: <file_path>  or  <file_path>;kwarg1=val;kwarg2=val
// Supported kwargs:
//  - minimum_null_length: Minimum length of a run of 0x00 bytes to be reported. Default: 40.
//  - crc16_chunk_size: Size, in bytes, of each chunk in the crc16_map. Default: file size split
//      into 16 chunks (rounded up). Max of 64 chunks.
```

The response is tightly-packet JSON, like:

```json
{
    "action": "get_file_map_v1",
    "file": "t1.bin",
    "sha256": "4f2d...ae91",
    "crc16": "0xee52",
    "size": 4794,
    "null_ranges": [
        [100,140],[194,1194],[4194,4794]
    ],
    "null_range_count": 3,
    "crc16_map": {
        "0":"0xaaa2","300":"0x0000",...,"4500":"0x0000"
    }
}
```

### Example Usage

```
CTS1+exec_blob_from_fs(blobs/get_file_map_v1.blob,0,your_file.bin)!
CTS1+exec_blob_from_fs(blobs/get_file_map_v1.blob,0,your_file.bin;minimum_null_length=100;crc16_chunk_size=4096)!
```

### Notes

1. Null ranges are `[start, end)` with an exclusive end, like a Python slice (`data[start:end]`).
    Each `crc16_map` key is a chunk's start offset; the chunk runs until the next key's offset (or the end of the file).
2. The CRC16 is the same algorithm as the ADCS file CRC16 (ADCS Firmware ICD `CRC_Calc()`).
3. If the response doesn't fit in the response buffer, it's silently cut off (incomplete JSON). Re-run with a larger `minimum_null_length` to fit fewer null ranges.


## `blobs/zip_folder_v1.blob`

Blob to pack the files in a folder into a single uncompressed `.zip` file, so that many small files (e.g., camera `.jpg` files) can be downlinked as one file.

### Description

```c
// Args Format: <folder_path>;<output_zip_path>[;kwarg1=val;kwarg2=val]
// - folder_path: Folder to read.
// - output_zip_path: Must not exist yet, and must not be inside folder_path (when recursive=true, that
//   includes its subfolders).
// Supported kwargs:
// - suffix_filter: Only include files with names ending in this (case-sensitive). Default: all files.
// - recursive (default "false"): "true" includes the files in subfolders, up to 3 levels below folder_path.
//   "false" ignores subfolders.
```

The response is tightly-packed JSON, like:

```json
{"action":"zip_folder_v1","folder":"camera/2026-11","zip":"camera/2026-11.zip","files_added":33,"files_failed":0,
 "folders_skipped":0,"zip_size":1004321,"hit_time_limit":false,"last_file":"2026-11-17_023451.jpg","duration_ms":12345}
```

### Example Usage

```
CTS1+exec_blob_from_fs(blobs/zip_folder_v1.blob,0,camera/2026-11;camera/2026-11.zip;suffix_filter=.jpg)!
CTS1+exec_blob_from_fs(blobs/zip_folder_v1.blob,0,camera;camera.zip;suffix_filter=.jpg;recursive=true)!
```

### Notes

1. Blocks the telecommand executor while running. It stops adding files after 50 seconds (`"hit_time_limit":true`), but the `.zip` is still valid.
2. If anything was left out (`files_failed`, `folders_skipped`, or `hit_time_limit`), the `.zip` contains a `_PARTIAL_ZIP.txt` file listing what was skipped, and why.
3. The `.zip` contains a `_zip_info.json` file, with the time it was made and the settings used.
4. The original files aren't deleted.


## `blobs/get_stored_beacons_v1.blob`

Companion to `extended_beacon_v6+`: scans every beacon stored in the beacon ring (all files in `beacon_ring/`) and downlinks the ones matching a filter (e.g., stored while the MPI was powered or active).

### Description

```c
// Args Format: <filters>  or  <filters>;kwarg1=val;kwarg2=val
// - filters: Filter name.
//   - MPI_POWERED: an MPI EPS channel (CH4 5V_MPI or CH12 12V_MPI) is on in eps_enabled_channels_bitfield.
//   - MPI_ACTIVE: mpi_rx_mode_enum is MPI_RX_MODE_SENSING_MODE.
//   - ALL: every stored beacon (use with the timestamp kwargs).
// Supported kwargs:
//  - start_unix_ms: Only beacons with unix_epoch_time_ms >= this. Default: no limit.
//  - end_unix_ms: Only beacons with unix_epoch_time_ms < this. Default: no limit.
//  - max_count: Stop after sending this many beacons. Default: 300.
// The run also stops after 50 seconds, whichever comes first.
```

The response is tightly-packed JSON, like:

```json
{"action":"get_stored_beacons_v1","scanned":3600,"matched":412,"sent":300,"tx_failed":0,
 "invalid":0,"files_read":20,"hit_max_count":1,"hit_time_limit":0}
```

### Example Usage

```
CTS1+exec_blob_from_fs(blobs/get_stored_beacons_v1.blob,0,MPI_POWERED)!
CTS1+exec_blob_from_fs(blobs/get_stored_beacons_v1.blob,0,MPI_ACTIVE;start_unix_ms=1764900000000;max_count=500)!
```

### Notes

1. Pacing: the AX100 TX queue holds ~20 packets. The first ~19 go back-to-back, then each send waits for the queue to drain at `COMMS_bulk_downlink_delay_per_packet_ms` per packet (default 208 ms).
2. Blocks the telecommand executor while running (it pets the STM32 watchdog itself), for at most 50 seconds (~230 beacons at 208 ms/packet). If `hit_time_limit` is 1, the scan stopped early, so `scanned`/`matched` only cover part of the ring. If `hit_max_count` or `hit_time_limit` is 1, re-run with a narrower `start_unix_ms`/`end_unix_ms` window (sent beacons are the first matches in file order, not the oldest).


## `blobs/recover_i2c_v1.blob`

Blob to diagnose and recover a stuck I2C bus (e.g., I2C1 stuck BUSY, so AX100 downlinks and ADCS commands all fail) without rebooting the OBC.

### Description

```c
// Args Format: <bus>;<mode>
//  - bus: I2C bus number, 1-4 (1=stack/AX100/ADCS, 2=antenna A, 3=antenna B, 4=OBC temp sensor).
//  - mode: What to do to the bus. Required.
//      - INFO_ONLY: Read-only. Only reports the registers and scan.
//      - ENSURE_RECOVERED: If the bus is stuck, reset the peripheral. If it's still stuck (e.g., a line
//          is still held low), also do a bus clear (9 SCL pulses + STOP), then reset the peripheral again.
//      - FORCE_RECOVER: Reset the peripheral, even if it doesn't look stuck.
//      - FORCE_BUS_CLEAR: Do a bus clear, then reset the peripheral, even if it doesn't look stuck.
```

Steps: scan the bus and then capture its registers and stuck reasons, do the recovery (if the mode calls for it), then scan the bus and capture its registers and stuck reasons again.

The response is tightly-packed JSON, like:

```json
{
    "action": "recover_i2c_v1", "bus": "I2C1", "mode": "ENSURE_RECOVERED",
    "before": {
        "scan": {"majority_state":"BUSY"},
        "registers": {"ISR":"0x00008001","CR1":"0x00000001","CR2":"0x02000000","hal_state":"0x20","hal_lock":false,"hal_err":"0x20","scl_level":1,"sda_level":1},
        "stuck": "BUSY_FLAG"
    },
    "recovery": {"peripheral_resets":1,"bus_clear_pulses":null,"init_status":0},
    "after": {"scan": {"majority_state":"ERROR","0x05":"OK","0x57":"OK"}, "registers": {...}, "stuck": "NOT_STUCK"}
}
```

### Example Usage

```
CTS1+exec_blob_from_fs(blobs/recover_i2c_v1.blob,0,1;INFO_ONLY)!
CTS1+exec_blob_from_fs(blobs/recover_i2c_v1.blob,0,1;ENSURE_RECOVERED)!
```

### Notes

1. Common potential registers states:
    * `ISR` bit 15 (BUSY) set, `scl_level`=1 and `sda_level`=1: a glitch looked like a START with no STOP. A peripheral reset fixes it.
    * `ISR` bits 15 (BUSY) and 1 (TXIS) set, `scl_level`=0: the OBC abandoned a transfer partway through, and is holding SCL low. A peripheral reset fixes it.
    * `sda_level`=0 after a peripheral reset: a device is holding SDA low. Needs a bus clear (`ENSURE_RECOVERED` does this automatically).
    * `hal_state` other than `0x20` (READY), or `hal_lock`=true: the HAL handle is stuck. A peripheral reset fixes it.
2. `stuck` (in `before` and `after`) says which checks found the bus stuck, joined with `+` (e.g. `BUSY_FLAG+HAL_LOCK`). Since tasks never yield mid-transfer, none of these should ever be true while the blob runs. The potential values in this field are:
    * `NOT_STUCK`: The bus is not stuck (nominal)
    * `BUSY_FLAG`: BUSY is set
    * `HAL_STATE`: the HAL handle isn't READY
    * `HAL_LOCK`: the HAL handle is locked
    * `SCL_LOW`/`SDA_LOW`: the line is held low, by the OBC or a device
3. The peripheral reset is an RCC reset plus `HAL_I2C_Init` (which also re-runs `HAL_I2C_MspInit`), giving the same config as at boot. `HAL_I2C_DeInit` isn't in the flight firmware, so it isn't used.
4. `bus_clear_pulses` is `null` if no bus clear was done, else the number of SCL pulses before SDA went high. `init_status` is `null` if no reset was done, else the `HAL_I2C_Init` status (0 = OK).


## `blobs/force_eps_watchdog_reset_v1.blob`

Blob to test the EPS watchdog: stalls the OBC for 6 minutes (petting only the STM32 watchdog), so the EPS watchdog (300 s timeout) should power-cycle the whole satellite ~5 minutes in.

The main motivation of this blob is to confirm that the EPS watchdog still functions when the EPS is in the glitched reporting-zeros state.

### Description

Takes no args. Busy-waits with `HAL_Delay(10 s)` then `STM32_pet_watchdog()`, in a loop, for 6 minutes. Since tasks are cooperative, `TASK_service_eps_watchdog` never runs during the stall. A warning is logged at the start, so the reason for the reset is in the logs.

If the stall finishes without a reset, the blob returns 1 with the response `force_eps_watchdog_reset_v1: stalled for 360 s, but the EPS watchdog did not reset the satellite`, and the OBC carries on as normal.

### Example Usage

```
# First, enable logging via UHF radio to see the progress/counter messages.
CTS1+log_set_sink_enabled_state(1,1)!

# Run the blob to force the EPS watchdog reset.
CTS1+exec_blob_from_fs(blobs/force_eps_watchdog_reset_v1.blob,0,0)!
```


## `blobs/enable_ax100_uart_fifo_v1.blob`

Blob to enable the FIFO on the AX100 UART (USART2), which the flight firmware disables at boot by mistake (causing some uplinked commands to arrive with corrupted arguments). If the FIFO is already enabled, it does nothing.

### Description

No args. Reads USART2 `CR1`; if `FIFOEN` (bit 29) is clear, calls `HAL_UARTEx_EnableFifoMode` with interrupts disabled. Returns 0 if the FIFO is enabled at the end, 1 if not.

The response is tightly-packed JSON, like:

```json
{
    "action": "enable_ax100_uart_fifo_v1", "uart_num": 2, "success": true, "did_enable": true, "hal_status": 0,
    "before": {"CR1":"0x0000002d","fifo_mode":"0x0"},
    "after": {"CR1":"0x2000002d","fifo_mode":"0x20000000"}
}
```

### Example Usage

```
CTS1+exec_blob_from_fs(blobs/enable_ax100_uart_fifo_v1.blob,0,0)!
```

### Notes

1. `success` is `true` if the FIFO is enabled at the end (whether this run enabled it or it already was). Matches return code 0.
2. `did_enable` is `false` and `hal_status` is `null` if the FIFO was already enabled (NO-OP).
3. The change doesn't survive a reboot. Re-run after every OBC reset.


## `blobs/patch_lfs_drivers_v1.blob`

Blob to patch the LittleFS flash erase driver function in RAM, so that slow block erases no longer make file writes fail ([issue #697](https://github.com/CalgaryToSpace/CTS-SAT-1-OBC-Firmware/issues/697)).

### Description

```c
// Args Format: <mode>
//  - INSTALL: Install the patch. Safe to re-run at any time:
//      - Already installed and intact: changes nothing (and allocates nothing).
//      - Installed, but damaged: installs a new copy elsewhere, leaking the memory of the old location.
//      - Another version of this blob is installed: may refuse (UNKNOWN_POINTER). UNINSTALL with that version first.
//  - STATUS: Read-only. Reports whether the patch is installed and intact, and its counters.
//  - UNINSTALL: Go back to the firmware's erase function, and free the patch's memory.
```

### Example Usage

```
CTS1+exec_blob_from_fs(blobs/patch_lfs_drivers_v1.blob,0,INSTALL)!
```

### Notes

1. The patch doesn't survive a reboot. Re-run after every OBC reset. Re-running while it's installed is a safe NO-OP.


## `blobs/analyze_mpi_data_v{1,2}.blob`

Blob to summarize an MPI science data file on-orbit (SHA256 and CRC16, frame counts, time syncs, date range, end-of-recording footer, and likely ion signals), to decide whether it's worth downlinking, and which byte ranges of it.

### Description

```c
// Args Format: <file_path>  or  <file_path>;kwarg1=val;kwarg2=val
// Supported kwargs:
//  - strong_threshold_dn: Minimum mean residual (DN) for a frame to be "strong". Default: 100.
//  - warmup_frames: Frames with a frame counter below this are skipped. Default: 80.
```

**What does the threshold mean?** The `strong_threshold_dn` argument is compared against an intermediate "minimum mean residual" value, which is intended to measure above the noise floor.
The noise floor is estimated as `mean(edge pixels)`.

Each valid frame (CRC passes, not a background frame, past the warm-up) gets a least-squares line fit through its edge pixels (0, 1, 63, 64), the same fit as cleaning step 2 in simple_sat_ops' `mpi_viewer`. The frame's signal is the mean residual above that line over the interior pixels (2..62). Frames at or above `strong_threshold_dn` are "strong", and runs of strong frames (frame counters at most 2 apart) are grouped into "strong signals".

Raw pixels sit on a ~1800-2000 DN pedestal, but the edges sit on it too, so it cancels: the signal evaluated against the threshold is effectively `mean(interior pixels) - mean(edge pixels)`. For example, in the 2026-07-21 recording, quiet frame 1000 has an interior mean of 1985 and an edge mean of 1920, giving 65 DN. Ion event frame 1072 has 2834 and 2293, giving 541 DN, with its middle pixels at ~3200. So the 200 DN threshold means "the interior averages 200 DN above the line through the edges". Edge pixels also rise during strong events, so this understates the true event amplitude.

The response is tightly-packed JSON, like (from the 2026-07-21 recording):

```json
{
    "action": "analyze_mpi_data_v2",
    "file": "mpi_data/2026-07-21.mpi",
    "sha256": "5d15...1471",
    "crc16": "0xf821",
    "size": 556728,
    "scanned_bytes": 556728,
    "timed_out": false,
    "frame_count": 2192,
    "valid_frame_count": 2044,
    "bad_frame_count": 148,
    "restitched_frame_count": 14,
    "background_frame_count": 8,
    "warmup_frame_count": 78,
    "frame_byte_range": [147, 556377],
    "time_sync_count": 17,
    "mpi_start_count": 1,
    "malformed_time_sync_count": 0,
    "earliest": {"timestamp_ms": 1784654580208, "datetime": "2026-07-21T172300.208Z_E"},
    "latest": {"timestamp_ms": 1784654699138, "datetime": "2026-07-21T172459.138Z_E"},
    "footer": {"uart_lost_bytes": 0, "reason_for_stopping": "TELECOMMAND"},
    "strong_threshold_dn": 200,
    "strong_frame_count": 8,
    "strong_signal_count": 2,
    "strong_signals": [
        {"bytes": [163704, 164464], "frames": [1070, 1074], "peak_mean_dn": 541, "peak_pixel": 35, "peak_pixel_dn": 985},
        {"bytes": [407868, 408324], "frames": [2666, 2668], "peak_mean_dn": 420, "peak_pixel": 39, "peak_pixel_dn": 742}
    ]
}
```

### Example Usage

```
CTS1+exec_blob_from_fs(blobs/analyze_mpi_data_v2.blob,0,mpi_data/your_file.mpi)!
CTS1+exec_blob_from_fs(blobs/analyze_mpi_data_v2.blob,0,mpi_data/your_file.mpi;strong_threshold_dn=100)!
CTS1+exec_blob_from_fs(blobs/analyze_mpi_data_v2.blob,0,mpi_data/your_file.mpi;strong_threshold_dn=150;warmup_frames=80)!
```

### Notes

1. Frames are 152 bytes, starting with the sync word `0x0C 0xFF 0xFF 0x0C` and ending with a CCITT CRC-16. `frame_count` is the number of sync words, and equals `valid_frame_count + bad_frame_count`. A frame is bad if its CRC fails (e.g., corrupted bytes from the MPI) or it's cut short by the next sync word. The firmware writes a time sync after each MPI buffer, usually mid-frame; the blob removes these before the CRC check, and `restitched_frame_count` counts the valid frames that had one removed. A restitched frame's byte range includes the time sync.
2. Background frames (the instrument's kept background, sent un-subtracted at ~20000 DN) and warm-up frames (before the instrument's first background estimate around frame 73, which read 1000s of DN high) are not searched for signals.
3. On the 2026 sample recordings, quiet frames' mean residual never exceeded ~120 DN, and the two ion events in the 2026-07-21 recording reached 420-541 DN. The noise floor is σ ≈ 30 DN (per-pixel noise of ~55 DN × √(1/61 + 1/4)), so the default 200 DN is ~6-7σ.
4. All byte ranges are `[start, end)` with an exclusive end, like a Python slice. `frames` is the inclusive `[first, last]` frame counter range. `peak_pixel_dn` is the largest single-pixel residual above the fitted line.
5. `time_sync_count` includes the `{"mpi_start":1,...}` header. `earliest`/`latest` are the time syncs with the smallest/largest `timestamp_ms` (not necessarily the first/last in the file), or `null` if there are none.
6. Only the first 10 strong signals are listed, to fit the 2048-byte response buffer; `strong_signal_count` counts all of them.
7. `sha256` and `crc16` cover the whole file. The CRC16 is the same algorithm as the ADCS file CRC16 (ADCS Firmware ICD `CRC_Calc()`), and the same as in `get_file_map_v1` and `bulk_downlink_start_v3`.
8. For files over 1.1 MB (1,100,000 bytes), `sha256` is `null` (skipped, to leave time for the analysis).
9. The blob has a hard run time limit of 11 seconds. If it's exceeded, the scan stops early and `timed_out` is `true`: `sha256` and `crc16` are then `null`, and every other field only covers the first `scanned_bytes` bytes of the file (`footer` is usually `null`, as it's at the end of the file). The limit is checked once per 2048-byte read, so it overshoots by at most a few tens of ms.

### Versions

* v1
    * Generally worked well.
    * Post-release bug: Crashes on large files (e.g., >2 MB).
    * Post-release bug: Frames with a time sync spliced into them failed their CRC and were counted as bad.
* v2
    * Frames with a time sync spliced into them are pieced back together before the CRC check, and counted in the new `restitched_frame_count` field. `valid_frame_count`/`bad_frame_count` are higher/lower than v1's for the same file.
    * Added the `crc16` field.
    * Added the `footer` field (`uart_lost_bytes`, `reason_for_stopping`).
    * `sha256` is `null` for files over 1.1 MB, to avoid a watchdog reset on very large files.
    * Reads 2048 bytes at a time (was 512).
    * Stops early after 11 seconds, with the new `timed_out` and `scanned_bytes` fields (`sha256`/`crc16` are `null` on a timeout).
    * Uses the faster embedded SHA256 (`blob_libs/sha256_fast.h`; ~1.75x fewer instructions than the firmware's).
    * `action` is now `analyze_mpi_data_v2` (version bump).


## `blobs/adcs_tweak_config_v1.blob`

This is a blob (executable) that changes a single field inside an ADCS configuration frame.

Motivation: Some ADCS configuration frames (e.g., the CubeSense config) have no dedicated
set/get telecommand in the main firmware, and the whole frame is too long to set by a single
telecommand. This blob does a read-modify-write of just one field, leaving every other byte as
the ADCS had it.

### Args Format

```
<command_id_set>;<command_id_get>;<parameters_length_bytes>;<field_to_update_offset_bits>;<field_to_update_length_bits>;<field_to_update_new_value_encoding>;<field_to_update_new_value>
```

- `command_id_set`: ADCS telecommand ID to write the config frame (e.g., 25 = Set CubeSense Config).
- `command_id_get`: ADCS telemetry ID to read the config frame (e.g., 203 = Get CubeSense Config).
- `parameters_length_bytes`: Length of the full config frame, in bytes (1 to 512).
- `field_to_update_offset_bits`: Offset of the field within the frame. Must be a multiple of 8.
- `field_to_update_length_bits`: Length of the field. Must be a multiple of 8.
- `field_to_update_new_value_encoding`: One of:
    - `"int"`: Decimal integer. Can be negative.
    - `"float"`: Decimal floating-point number (e.g., `"-1.25e-3"`). Field length must be 32 bits
        (float) or 64 bits (double).
    - `"hex"`: Raw bytes of hex, in the order they appear in the frame (i.e., little-endian for
        ADCS integers). Spaces/underscores are ignored. No `"0x"` prefix.
- `field_to_update_new_value`: The new value, in the given encoding.

### Description of Blob

1. Reads the full existing config frame from the ADCS (using `command_id_get` arg).
2. Logs the full existing config frame as hex (for recovery, if needed).
3. Overwrites only the bytes of the target field with the new value.
4. Writes the full modified config frame to the ADCS (using `command_id_set` arg).
5. Reads the full config frame again, and confirms the target field holds the new value.
6. Sends a telecommand response with the old, new, and read-back values of the field.

### Notes

1. This blob does NOT save the config to the ADCS's flash (`ADCS_COMMAND_SAVE_CONFIG`). The change
    is lost on an ADCS reset unless the config is saved separately.
2. The largest configuration message is ADCS Configuration (Set/Get ID: 20/206), which is
    504 bytes of parameters. Reconfiguring via that is supported.
3. `other_bytes_changed` counts bytes outside the target field which read back differently from
    what was written. It's not an error by itself, but when non-zero, the read-back frame is logged as hex.
4. If the `result` is `VERIFY_MISMATCH` (return code 33), the set command was accepted, but the
    field didn't read back as the new value.

### Example Usage

After uplinking the blob as `blobs/adcs_tweak_config_v1.blob`, run the following to set the
CubeSense Cam1 exposure time to value 23:

```
CTS1+exec_blob_from_fs(blobs/adcs_tweak_config_v1.blob,0,25;203;112;64;16;int;23)!
```

The same thing, using the `"hex"` encoding (23 = 0x0017, which is `"1700"` little-endian):

```
CTS1+exec_blob_from_fs(blobs/adcs_tweak_config_v1.blob,0,25;203;112;64;16;hex;1700)!
```

### Response

The response is tightly-packed JSON, like:

```json
{
    "action": "adcs_tweak_config_v1",
    "result": "OK",
    "set_id": 25,
    "get_id": 203,
    "len": 112,
    "field_offset_bytes": 8,
    "field_length_bytes": 2,
    "old": "0a00",
    "new": "1700",
    "readback": "1700",
    "other_bytes_changed": 0
}
```


## `blobs/camera_capture_v3.blob`

This is a blob (executable) that replaces the "CTS1+camera_capture" telecommand ("v1").

Motivation: The built-in `camera_capture` telecommand has a small bug where certain captures
of complex (large) images end early. Since we're upgrading it anyway, there are a few new features.

### Description

```
 Args Format: <img_file_path>;<lighting_mode>[;kwarg=val]
 - lighting_mode: single char: d (daylight), m (medium), n (night), s (solar sail contrast)
 Supported kwargs:
 - power_after (default "auto"): camera power after a capture runs:
   - "auto": leave the camera on if any more captures (camera_capture telecommand, or
     exec_blob_from_fs of any camera_capture blob version) are pending in the agenda, unless a
     camera_setup is scheduled to run before the next one (it powers the camera on itself); else off.
   - "on": always leave it on. "off": always turn it off.
   On errors before/while triggering the capture (or writing the .img header right after the
   trigger), the camera is always turned off.
 - keep_img (default "false"): "true" keeps the raw .img file. "false" deletes it after a fully
   successful run ("result":"OK" and "complete":true). On any problem, the .img is kept regardless.
```

### New Features
1. The `.img` file is converted to a `.jpg` file (saved alongside the original, which is then deleted unless `keep_img=true`).
2. Metadata (timestamp, ADCS attitude, Coarse Sun Sensor values) is written to the `.img` file as text and to the `.jpg` file as EXIF metadata.

### Usage Example
After uplinking the blob as "blobs/camera_capture_v3.blob", run:

```
CTS1+exec_blob_from_fs(blobs/camera_capture_v3.blob,0,camera/2026-11/2026-11-17_023451.img;d)!
```

This will produce `camera/2026-11/2026-11-17_023451.jpg`. The raw
`camera/2026-11/2026-11-17_023451.img` is deleted on success, unless `;keep_img=true` is added
(it's always kept if anything went wrong; see `"img_deleted"` in the response).

### Notes
 1. `CTS1+camera_setup()!` is optional. If the camera is not setup yet, this blob runs the camera
    setup itself, then waits CAM_SETUP_WAIT_MS (8 seconds). If it's already setup, the setup procedure and delay are skipped.
 2. In the image capture example above, the `.jpg` file generated will have the filename
    `camera/2026-11/2026-11-17_023451.jpg`. The `.jpg` file is much smaller (about half the filesize),
    and is recommended for downlinking.
 3. To force the camera off after the capture (e.g., ignoring pending captures), add `;power_after=off`:
    `CTS1+exec_blob_from_fs(blobs/camera_capture_v3.blob,0,camera/2026-11/2026-11-17_023451.img;d;power_after=off)!`.
    The response's `"cam_left_on"`, `"capture_pending"` and `"setup_first"` show what happened.

### Versions

* v1
    * Built-in `CTS1+camera_capture(...)` telecommand.
    * Bug: The transfer from the camera finishes early sometimes, truncating the image contents, leaving a section of the image gray.
* v2
    * Fix: Early timeouts caused images to be chopped off; fixed in this version.
    * Feature: The `.img` files have a header with a timestamp and ADCS attitude data.
    * Feature: The `.img` file is converted to a `.jpg` file (which has a smaller file size, and has EXIF metadata).
* v3
    * Safety: The `.img` to `.jpg` conversion is capped at 60 seconds.
    * Feature: The header includes the raw Coarse Sun Sensor (CSS) values, keyed by face name.
    * Change: Target longitude/latitude in the header have 5 decimal places (was 6).
    * Feature: Runs the camera setup (power-on + baud rate change, then an 8 s wait) if the camera's EPS channel is off, so `CTS1+camera_setup()!` is no longer needed first.
    * Feature: Optional `power_after` kwarg (`power_after=auto|on|off`). By default (`auto`), the camera is left on if more captures are pending in the agenda, saving the setup and 8 s wait on the next capture.
    * Change: The `.img` is deleted after a fully successful run (saves space). Add `keep_img=true` to keep it.
    * Feature: The header includes `"pre_capture_ms"`: time from the blob starting to the capture timestamp (camera setup, file open, allocating the `.img`'s first block, ADCS queries, DMA start).
    * Fix: The `.img`'s first flash block is allocated and erased before the capture (with the `START_CAM:` write), not on the first camera-data write. That write could take long enough (free-block scan + erase) to overflow the ~1.4 s DMA buffer, losing the first and second half-buffers of the image. New `"prealloc_ms"` and `"max_write_ms"` in `"capture"` show the timings.
    * Fix: `"epoch_ms"` is read immediately before the capture trigger is sent (was: before the `.img` header write and DMA setup, which could make it tens to hundreds of ms early). The header is now written right after the trigger.
    * Feature: The camera's final `@FACE` telemetry sentence is decoded into `"cam_telemetry"` in the response (image sentence count, sync tries, exact JPEG size, input/core voltage (`_mV`) and current (`_mA`), baud rate, camera firmware version), and added as `"cam_telemetry"` to the metadata JSON in the `.jpg`'s EXIF ImageDescription.
    * Feature: The capture ends as soon as the `@FACE` sentence arrives (`"end_reason":"telemetry_received"`), instead of waiting out the 2 s idle timeout.
    * Feature: `"complete"` in `"jpg_result"`: true only when every sentence `@FACE` announced arrived in order and the data matches its JPEG size. The camera's padding after the end of the JPEG is then trimmed off, and only then is the `.img` deleted.
