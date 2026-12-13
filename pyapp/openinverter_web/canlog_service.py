"""Raw CAN bus logger service for the PC backend.

Mirrors src/can_raw_logger.cpp on the ESP32: RX and TX taps feed a fixed
SPSC-style ring, one writer thread appends 20-byte records to a canlog-*.bin
file (identical layout, see canlog.py), and storage-full rotation deletes
only this logger's own older canlog-* files. The status dict uses the same
keys as the firmware's canRawLogStatusJson() so the shared frontend card
works unchanged on both backends; frames/bytes count records actually
written to the file, and persist after stop until the next start.
"""

import shutil
import threading
import time
from pathlib import Path

from .canlog import (CANLOG_FLOOR_BYTES, RECORD_SIZE, CanlogWriter,
                     rotate_canlogs)

RING_RECORDS = 4096        # ring capacity in records (~80 KiB of tuples)
DRAIN_MAX = 256            # records moved to the file per writer pass
FLUSH_INTERVAL = 2.0       # seconds between file flushes
SPACE_CHECK_INTERVAL = 5.0  # seconds between free-space checks
STOP_JOIN_TIMEOUT = 3.0


class CanlogService:
    def __init__(self, settings, storage, flasher=None):
        self._settings = settings
        self._dir = Path(storage.data_dir) / "canlog"
        self._flasher = flasher
        self._lock = threading.Lock()
        self._ring = [None] * RING_RECORDS
        self._head = 0
        self._tail = 0
        self._drops = 0
        self._notify = threading.Event()
        self._stop = threading.Event()
        self._thread = None
        self._writer = None
        self._active = False
        self._error = ""
        self._path = ""
        self._frames = 0
        self._bytes = 0

    # ---- control ----

    def start(self):
        """Returns (ok, error). Refuses when already active, when a fault is
        latched, or while a CAN firmware update owns the bus."""
        with self._lock:
            if self._active:
                return False, "raw CAN logger already active"
            if self._error:
                return False, "raw CAN logger fault latched; stop it first"
            if self._flasher is not None and self._flasher.busy():
                return False, "CAN firmware update in progress"
            path = self._pick_path()
            if path is None:
                return False, "could not create CAN log file"
            self._dir.mkdir(parents=True, exist_ok=True)
            writer = CanlogWriter(path, self._settings.can_bitrate,
                                  self._settings.can_node_id,
                                  start_epoch_ms=int(time.time() * 1000))
            try:
                writer.open()
            except OSError:
                return False, "could not create CAN log file"
            if shutil.disk_usage(self._dir).free < CANLOG_FLOOR_BYTES:
                _deleted, ok = rotate_canlogs(self._dir, CANLOG_FLOOR_BYTES,
                                              keep=path)
                if not ok:
                    writer.close()
                    return False, "disk nearly full and no older CAN logs to delete"
            self._writer = writer
            self._path = str(path)
            self._frames = 0
            self._bytes = 0
            self._drops = 0
            self._head = self._tail = 0
            self._ring = [None] * RING_RECORDS
            self._stop.clear()
            self._active = True
            self._thread = threading.Thread(target=self._run,
                                            name="canlog-writer", daemon=True)
            self._thread.start()
            return True, ""

    def stop(self):
        """Returns (ok, error). Signals the writer thread, joins it, and
        clears any latched fault. ESP32 parity: 'log can stop' is the only
        way to clear a fault."""
        self._stop.set()
        self._notify.set()
        thread, self._thread = self._thread, None
        if thread is not None:
            thread.join(STOP_JOIN_TIMEOUT)
            if thread.is_alive():
                return False, "previous log file still closing"
        with self._lock:
            self._active = False
            self._error = ""
        return True, ""

    def status(self):
        with self._lock:
            return {
                "active": self._active,
                "path": self._path,
                "frames": self._frames,
                "bytes": self._bytes,
                "drops": self._drops,
                "error": self._error,
            }

    # ---- bus taps (called from the RX pump thread and send() callers) ----

    def push(self, msg, is_tx):
        """Enqueue one python-can Message. No-op while inactive; drops the
        newest frame when the ring is full (counted in status drops)."""
        if not self._active:
            return
        ts = getattr(msg, "timestamp", None) or time.time()
        entry = (ts, msg.arbitration_id, bytes(msg.data),
                 bool(msg.is_extended_id), bool(msg.is_remote_frame),
                 bool(is_tx))
        with self._lock:
            nxt = (self._head + 1) % RING_RECORDS
            if nxt == self._tail:
                self._drops += 1
            else:
                self._ring[self._head] = entry
                self._head = nxt
        self._notify.set()

    # ---- writer thread ----

    def _run(self):
        writer = self._writer
        last_flush = last_space = time.monotonic()
        try:
            while not self._stop.is_set():
                if self._flasher is not None and self._flasher.busy():
                    self._latch("CAN firmware update owns the bus")
                    break
                self._drain(writer)
                now = time.monotonic()
                if now - last_flush >= FLUSH_INTERVAL:
                    writer.flush()
                    last_flush = now
                if now - last_space >= SPACE_CHECK_INTERVAL:
                    last_space = now
                    if not self._check_space(writer):
                        self._latch("disk full; no older CAN logs to delete")
                        break
                self._notify.wait(0.05)
                self._notify.clear()
        except OSError:
            self._latch("disk write failed")
        finally:
            try:
                self._drain(writer)  # no data loss on stop/fault
                writer.close()
            except OSError:
                self._latch("disk write failed")

    def _drain(self, writer):
        batch = []
        with self._lock:
            while self._tail != self._head and len(batch) < DRAIN_MAX:
                batch.append(self._ring[self._tail])
                self._ring[self._tail] = None
                self._tail = (self._tail + 1) % RING_RECORDS
        written = 0
        for ts, can_id, data, extended, rtr, tx in batch:
            writer.append(ts, can_id, data, extended, rtr, tx)
            written += 1
        if written:
            # One lock acquisition per batch: the tap threads push under the
            # same lock, so per-record updates would contend during drains.
            with self._lock:
                self._frames += written
                self._bytes += written * RECORD_SIZE

    def _check_space(self, writer):
        if shutil.disk_usage(self._dir).free >= CANLOG_FLOOR_BYTES:
            return True
        return writer.rotate()

    def _latch(self, error):
        with self._lock:
            self._active = False
            self._error = error

    def _pick_path(self):
        stamp = time.strftime("%Y-%m-%d-%H-%M-%S")
        for n in range(1, 1000):
            p = self._dir / ("canlog-%s_%d.bin" % (stamp, n))
            if not p.exists():
                return p
        return None