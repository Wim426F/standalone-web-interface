"""Raw CAN bus log format, writer and offline converter.

The ESP32 firmware writes the identical layout from src/can_raw_logger.h;
this module is the PC backend's writer plus the CSV converter
(tools/canlog2csv.py, or `python -m openinverter_web.canlog`).

File layout (little-endian):

  header (32 bytes, written once at file creation)
    0   8  magic "OICANLOG" (the planned \\x01 version suffix does not fit an
           8-byte field; the magic itself identifies format v1)
    8   8  startEpochMs u64 - wall-clock epoch ms at start, 0 = relative-only
    16  4  bitrate u32 (125000/250000/500000)
    20  4  nodeId u8 + 3 reserved bytes
    24  8  reserved (0)

  record (20 bytes, appended per frame)
    0   4  tsUs u32 - microseconds within the session, wraps at 2^32
    4   4  idFlags u32 - bits 0-28 arbitration id, 29 IDE, 30 RTR,
           31 direction (0 = RX, 1 = TX)
    8   2  dlc u16 (0-8)
    10  2  pad (0)
    12  8  data, zero-padded to 8 bytes

tsUs wraps every ~71.6 min; iter_records() rebuilds a u64 by summing
consecutive deltas (robust to ring-buffer drops while gaps stay under one
wrap period; backward steps under 1 s from tap reordering are clamped to
zero delta). Storage-full rotation deletes only this logger's own
canlog-*.bin files, oldest first - never any other file.
"""

import argparse
import csv
import shutil
import struct
import sys
from pathlib import Path

MAGIC = b"OICANLOG"
HEADER_SIZE = 32
RECORD_SIZE = 20
HEADER_FMT = "<8sQI4s4s4s"
RECORD_FMT = "<IIHH8s"
ID_MASK = 0x1FFF_FFFF
FLAG_IDE = 1 << 29
FLAG_RTR = 1 << 30
FLAG_TX = 1 << 31
CANLOG_GLOB = "canlog-*.bin"
CANLOG_FLOOR_BYTES = 2 * 1024 * 1024


def pack_header(start_epoch_ms, bitrate, node_id=0):
    return struct.pack(HEADER_FMT, MAGIC, int(start_epoch_ms), int(bitrate),
                       bytes([int(node_id) & 0xFF, 0, 0, 0]), b"\0\0\0\0", b"\0\0\0\0")


def read_header(path):
    with open(path, "rb") as f:
        buf = f.read(HEADER_SIZE)
    if len(buf) < HEADER_SIZE:
        raise ValueError("not a canlog file: header truncated")
    magic, start_epoch_ms, bitrate, node, _r1, _r2 = struct.unpack(HEADER_FMT, buf)
    if magic != MAGIC:
        raise ValueError("not a canlog file: bad magic")
    return {"start_epoch_ms": start_epoch_ms, "bitrate": bitrate, "node_id": node[0]}


def pack_record(ts_us, arbitration_id, data, extended=False, remote=False, tx=False):
    data = bytes(data)
    dlc = min(len(data), 8)
    flags = int(arbitration_id) & ID_MASK
    if extended:
        flags |= FLAG_IDE
    if remote:
        flags |= FLAG_RTR
    if tx:
        flags |= FLAG_TX
    return struct.pack(RECORD_FMT, int(ts_us) & 0xFFFFFFFF, flags, dlc, 0,
                       data[:dlc].ljust(8, b"\0"))


def unpack_record(buf):
    ts_us, flags, dlc, _pad, data = struct.unpack(RECORD_FMT, buf)
    return {
        "ts_us": ts_us,
        "id": flags & ID_MASK,
        "tx": bool(flags & FLAG_TX),
        "extended": bool(flags & FLAG_IDE),
        "rtr": bool(flags & FLAG_RTR),
        "dlc": dlc,
        "data": bytes(data[:dlc]),
    }


class CanlogWriter:
    """Append-only raw CAN log file: header at open, 20-byte records, rotation.

    append() takes the frame timestamp in epoch seconds; tsUs is measured
    from start_epoch_ms (frames arriving earlier clamp to 0). OSError from
    the underlying file propagates to the caller, which stops the logger and
    latches the error - the writer never retries or restarts on its own.
    """

    def __init__(self, path, bitrate, node_id=0, start_epoch_ms=0,
                 floor_bytes=CANLOG_FLOOR_BYTES):
        self.path = Path(path)
        self.bitrate = int(bitrate)
        self.node_id = int(node_id)
        self.start_epoch_ms = int(start_epoch_ms)
        self.floor_bytes = int(floor_bytes)
        self.frames = 0
        self.bytes = 0
        self._file = None
        self._start_s = self.start_epoch_ms / 1000.0

    def open(self):
        if self._file is not None:
            raise RuntimeError("canlog writer already open")
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self._file = open(self.path, "wb")
        self._file.write(pack_header(self.start_epoch_ms, self.bitrate, self.node_id))
        self._file.flush()  # the header must survive a crash before the first record
        self.frames = 0
        self.bytes = 0

    def append(self, ts, arbitration_id, data, extended=False, remote=False, tx=False):
        if self._file is None:
            raise RuntimeError("canlog writer not open")
        # round(), not int(): float64 epoch seconds carry ~0.25 us of error at
        # 1.7e9, and truncation would shave a microsecond off every record.
        ts_us = round((float(ts) - self._start_s) * 1_000_000)
        if ts_us < 0:
            ts_us = 0
        self._file.write(pack_record(ts_us, arbitration_id, data, extended, remote, tx))
        self.frames += 1
        self.bytes += RECORD_SIZE

    def flush(self):
        if self._file is not None:
            self._file.flush()

    def rotate(self):
        """Free space below the floor by deleting older canlog-*.bin files.

        Returns False when the floor is still not met after every older file
        is gone; the caller then stops the logger with a latched error.
        """
        _deleted, ok = rotate_canlogs(self.path.parent, self.floor_bytes, keep=self.path)
        return ok

    def close(self):
        f, self._file = self._file, None
        if f is None:
            return
        try:
            f.flush()
        finally:
            f.close()

    def __enter__(self):
        self.open()
        return self

    def __exit__(self, *exc):
        self.close()


def rotate_canlogs(directory, floor_bytes, keep=None):
    """Delete the oldest canlog-*.bin files in `directory` until free space is
    at least floor_bytes. Only canlog-* files are ever touched, and `keep`
    (the file being written) is skipped. Returns (deleted_names, ok); ok is
    False when the floor is still not met after all older files are deleted.
    """
    directory = Path(directory)
    keep_name = Path(keep).name if keep else None
    candidates = []
    for p in directory.glob(CANLOG_GLOB):
        if not p.is_file() or (keep_name is not None and p.name == keep_name):
            continue
        try:
            mtime = p.stat().st_mtime_ns
        except OSError:
            continue
        candidates.append((mtime, p.name, p))
    candidates.sort(key=lambda c: (c[0], c[1]))
    deleted = []
    free = shutil.disk_usage(directory).free
    for _mtime, name, p in candidates:
        if free >= floor_bytes:
            break
        try:
            p.unlink()
        except OSError:
            continue
        deleted.append(name)
        free = shutil.disk_usage(directory).free
    return deleted, free >= floor_bytes


def iter_records(path):
    """Yield one dict per record, rebuilding the u64 session timestamp from
    consecutive u32 deltas. Backward steps under 1 s (tap reordering) clamp
    to a zero delta; a torn trailing record ends the stream."""
    header = read_header(path)
    base_ms = header["start_epoch_ms"]
    ts64 = 0
    first = True
    with open(path, "rb") as f:
        f.seek(HEADER_SIZE)
        while True:
            buf = f.read(RECORD_SIZE)
            if len(buf) < RECORD_SIZE:
                break
            rec = unpack_record(buf)
            if first:
                ts64 = rec["ts_us"]
                first = False
            else:
                delta = (rec["ts_us"] - ts64) & 0xFFFFFFFF
                # A delta within 1 s below the wrap period is a backward step
                # (the RX and TX taps stamp independently), not a real gap:
                # clamp it so one reordered record cannot shift the whole
                # stream by ~71.6 min. Forward gaps - including bus silences
                # spanning whole wrap periods - stay intact.
                if delta > 0xFFFF_FFFF - 1_000_000:
                    delta = 0
                ts64 += delta
            rec["ts_us"] = ts64
            rec["epoch_ms"] = base_ms + ts64 // 1000 if base_ms else None
            yield rec


def main(argv=None):
    ap = argparse.ArgumentParser(
        prog="canlog2csv",
        description="Convert a raw CAN log (canlog-*.bin) to CSV.")
    ap.add_argument("file", help="canlog .bin file to convert")
    ap.add_argument("-o", "--output", help="CSV output path (default: stdout)")
    args = ap.parse_args(argv)
    try:
        read_header(args.file)
    except (OSError, ValueError) as e:
        print("canlog2csv: %s" % e, file=sys.stderr)
        return 2
    out = open(args.output, "w", newline="") if args.output else sys.stdout
    try:
        w = csv.writer(out)
        w.writerow(["ts_us", "epoch_ms", "id", "direction", "extended", "rtr", "dlc", "data_hex"])
        for rec in iter_records(args.file):
            w.writerow([rec["ts_us"],
                        "" if rec["epoch_ms"] is None else rec["epoch_ms"],
                        rec["id"],
                        "TX" if rec["tx"] else "RX",
                        int(rec["extended"]),
                        int(rec["rtr"]),
                        rec["dlc"],
                        rec["data"].hex()])
    except (OSError, ValueError) as e:
        print("canlog2csv: %s" % e, file=sys.stderr)
        return 2
    finally:
        if out is not sys.stdout:
            out.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())