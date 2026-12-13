"""CanlogService: lifecycle, bus taps, fault latching and rotation.

Uses the shared Rig (virtual bus + simulator); the simulator broadcasts
0x123 every ~0.5 s, which gives every logging test a real RX stream.
"""

import os
import time
from pathlib import Path
from types import SimpleNamespace

from openinverter_web.canlog import iter_records, read_header
from openinverter_web.canlog_service import CanlogService


class FakeFlasher:
    def __init__(self):
        self.busy_flag = False

    def busy(self):
        return self.busy_flag


class FakeMsg:
    """Minimal stand-in for a python-can Message (no bus involved)."""
    timestamp = time.time()
    arbitration_id = 0x100
    data = b"\0"
    is_extended_id = False
    is_remote_frame = False


def make_service(rig, flasher=None):
    return CanlogService(rig.settings, rig.storage, flasher or FakeFlasher())


def wait_for(cond, timeout=5.0, msg="condition"):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if cond():
            return True
        time.sleep(0.02)
    raise AssertionError("timeout waiting for " + msg)


def test_start_stop_status_roundtrip(rig):
    rig.settings.can_node_id = 42
    svc = make_service(rig)
    st = svc.status()
    assert st == {"active": False, "path": "", "frames": 0, "bytes": 0,
                  "drops": 0, "error": ""}

    ok, err = svc.start()
    assert ok and err == ""
    st = svc.status()
    assert st["active"] is True and st["path"].endswith(".bin")
    hdr = read_header(st["path"])
    assert hdr["bitrate"] == 500000 and hdr["node_id"] == 42
    assert abs(hdr["start_epoch_ms"] - time.time() * 1000) < 5000

    rig.bus.set_raw_tap(svc.push)
    rig.bus.send(0x321, b"\xAA\xBB")
    wait_for(lambda: svc.status()["frames"] >= 2, msg="TX + a sim RX frame")
    ok, _ = svc.stop()
    assert ok
    st = svc.status()
    assert st["active"] is False and st["frames"] >= 2 and st["bytes"] == st["frames"] * 20
    assert Path(st["path"]).is_file()

    recs = list(iter_records(st["path"]))
    assert len(recs) == st["frames"]
    ts = [r["ts_us"] for r in recs]
    assert ts == sorted(ts)  # session timestamps never go backwards
    assert any(r["id"] == 0x321 and r["data"] == b"\xaa\xbb" and r["tx"] for r in recs)
    assert any(r["id"] == 0x123 and not r["tx"] for r in recs)

    # restart: counters reset, a fresh file is picked
    ok, _ = svc.start()
    assert ok
    st2 = svc.status()
    assert st2["frames"] == 0 and st2["bytes"] == 0 and st2["path"] != st["path"]
    svc.stop()


def test_stop_drains_pending_ring(rig):
    svc = make_service(rig)
    assert svc.start()[0]
    for i in range(10):
        svc.push(FakeMsg(), i % 2 == 0)
    ok, _ = svc.stop()  # the writer thread's finally drains what is left
    assert ok
    st = svc.status()
    assert st["frames"] == 10 and st["active"] is False


def test_start_refusals(rig):
    fl = FakeFlasher()
    svc = make_service(rig, fl)
    assert svc.start()[0]
    ok, err = svc.start()
    assert not ok and err == "raw CAN logger already active"
    svc.stop()
    fl.busy_flag = True
    ok, err = svc.start()
    assert not ok and err == "CAN firmware update in progress"
    fl.busy_flag = False


def test_flasher_busy_stops_active_logger(rig):
    fl = FakeFlasher()
    svc = make_service(rig, fl)
    assert svc.start()[0]
    rig.bus.set_raw_tap(svc.push)
    fl.busy_flag = True
    wait_for(lambda: svc.status()["error"] != "", msg="flasher fault")
    st = svc.status()
    assert st["error"] == "CAN firmware update owns the bus"
    assert st["active"] is False
    assert svc.start()[1] == "raw CAN logger fault latched; stop it first"
    fl.busy_flag = False
    svc.stop()  # stop clears the latched fault
    assert svc.status()["error"] == ""
    assert svc.start()[0]
    svc.stop()


def test_write_failure_latches_fault(rig, monkeypatch):
    from openinverter_web.canlog import CanlogWriter

    def bad_append(self, *a, **k):
        raise OSError("boom")

    monkeypatch.setattr(CanlogWriter, "append", bad_append)
    svc = make_service(rig)
    assert svc.start()[0]
    rig.bus.set_raw_tap(svc.push)
    rig.bus.send(0x321, b"\x01")
    wait_for(lambda: svc.status()["error"] != "", msg="write fault")
    st = svc.status()
    assert st["error"] == "disk write failed" and st["active"] is False
    assert svc.start()[1] == "raw CAN logger fault latched; stop it first"
    svc.stop()
    assert svc.status()["error"] == ""


def test_ring_overflow_drops_newest(rig, monkeypatch):
    import openinverter_web.canlog_service as m
    monkeypatch.setattr(m, "DRAIN_MAX", 0)  # freeze the drain so the ring fills
    svc = make_service(rig)
    assert svc.start()[0]
    for _i in range(m.RING_RECORDS + 50):
        svc.push(FakeMsg(), False)
    st = svc.status()
    assert st["drops"] == 51 and st["frames"] == 0  # RING-1 usable slots
    svc.stop()


def test_rotation_deletes_oldest_canlog_files_only(rig, monkeypatch):
    import openinverter_web.canlog_service as m
    log_dir = Path(rig.storage.data_dir) / "canlog"
    log_dir.mkdir(parents=True)
    oldest = log_dir / "canlog-2020-01-01-00-00-00_1.bin"
    oldest.write_bytes(b"x" * 100)
    os.utime(oldest, (0, 0))
    newer = log_dir / "canlog-2021-01-01-00-00-00_1.bin"
    newer.write_bytes(b"y" * 100)
    os.utime(newer, (1, 1))
    other = log_dir / "keepme.json"
    other.write_text("{}")

    # service space check, rotate pre-check, rotate post-delete: floor met
    frees = [1024 * 1024, 1024 * 1024, 10 * 1024 * 1024]
    monkeypatch.setattr(m.shutil, "disk_usage",
                        lambda p: SimpleNamespace(free=frees.pop(0) if len(frees) > 1 else frees[-1]))
    ok, err = make_service(rig).start()
    assert ok, err
    assert not oldest.exists()          # deleted: oldest canlog-* first
    assert newer.is_file()              # untouched
    assert other.is_file()              # never touches non-canlog files
    make_service(rig).stop()


def test_rotation_without_older_files_fails_start(rig, monkeypatch):
    import openinverter_web.canlog_service as m
    log_dir = Path(rig.storage.data_dir) / "canlog"
    log_dir.mkdir(parents=True)
    other = log_dir / "keepme.json"
    other.write_text("{}")
    monkeypatch.setattr(m.shutil, "disk_usage",
                        lambda p: SimpleNamespace(free=1024 * 1024))
    ok, err = make_service(rig).start()
    assert not ok and err == "disk nearly full and no older CAN logs to delete"
    assert other.is_file()