import csv
from pathlib import Path

from openinverter_web import canlog
from openinverter_web.canlog import CanlogWriter, iter_records, read_header, rotate_canlogs

START_MS = 1_700_000_000_000
START_S = START_MS / 1000.0

# Byte-for-byte shared with test/test_can_raw_logger (the firmware writer
# must reproduce these exact bytes). Regenerate after a format change:
#   python -c "from openinverter_web import canlog; open('test/fixtures/canlog_golden.bin','wb').write(canlog.pack_header(1797163395000, 500000, 42) + canlog.pack_record(0, 0x123, bytes([1,2,3])) + canlog.pack_record(12345, 0x1ABCDEF0, bytes(range(8)), extended=True, tx=True) + canlog.pack_record(2000000, 0x7FF, b'', remote=True))"
GOLDEN_PATH = Path(__file__).resolve().parents[2] / "test" / "fixtures" / "canlog_golden.bin"


def write_log(tmp_path, frames, start_ms=START_MS, name="canlog-test.bin"):
    path = tmp_path / name
    with CanlogWriter(path, 500000, node_id=33, start_epoch_ms=start_ms) as w:
        for ts, arb_id, data, kw in frames:
            w.append(ts, arb_id, data, **kw)
    return path


def test_roundtrip_header_and_records(tmp_path):
    path = write_log(tmp_path, [
        (START_S, 0x123, bytes([1, 2, 3]), {}),
        (START_S + 0.5, 0x1ABCDEF0, bytes(range(8)), {"extended": True, "tx": True}),
        (START_S + 1.0, 0x456, b"", {"remote": True}),
    ])
    header = read_header(path)
    assert header == {"start_epoch_ms": START_MS, "bitrate": 500000, "node_id": 33}
    recs = list(iter_records(path))
    assert len(recs) == 3
    assert recs[0]["ts_us"] == 0
    assert recs[0]["epoch_ms"] == START_MS
    assert recs[0]["id"] == 0x123 and recs[0]["dlc"] == 3
    assert recs[0]["data"] == b"\x01\x02\x03"
    assert recs[0]["tx"] is False and recs[0]["extended"] is False and recs[0]["rtr"] is False
    assert recs[1]["ts_us"] == 500_000 and recs[1]["epoch_ms"] == START_MS + 500
    assert recs[1]["id"] == 0x1ABCDEF0 and recs[1]["tx"] is True and recs[1]["extended"] is True
    assert recs[2]["dlc"] == 0 and recs[2]["rtr"] is True and recs[2]["data"] == b""


def test_pack_record_pads_and_truncates(tmp_path):
    buf = canlog.pack_record(2**32 + 7, 0x1FFFFFFF, b"\xAA\xBB", extended=True, tx=True)
    assert len(buf) == canlog.RECORD_SIZE
    rec = canlog.unpack_record(buf)
    # u64 timestamps: values past the old 2^32 wrap point survive intact.
    assert rec["ts_us"] == 2**32 + 7 and rec["dlc"] == 2 and rec["data"] == b"\xAA\xBB"
    assert rec["extended"] and rec["tx"] and not rec["rtr"] and rec["id"] == 0x1FFFFFFF
    # data longer than 8 bytes is truncated to dlc 8
    long_rec = canlog.unpack_record(canlog.pack_record(0, 1, bytes(range(12))))
    assert long_rec["dlc"] == 8 and long_rec["data"] == bytes(range(8))


def test_negative_ts_clamps_to_zero(tmp_path):
    path = write_log(tmp_path, [(START_S - 5.0, 1, b"\x01", {})])
    assert list(iter_records(path))[0]["ts_us"] == 0


def test_timestamps_beyond_u32_survive(tmp_path):
    # Sessions run for hours; timestamps past the old 2^32 us wrap point
    # (~71.6 min) must round-trip exactly - no reconstruction, no clamping.
    start_ms = 1_000_000  # start_s = 1000.0
    wrap = 2**32
    path = write_log(tmp_path, [
        (1000.0 + (wrap - 16) / 1e6, 1, b"\x00", {}),
        (1000.0 + (wrap - 6) / 1e6, 2, b"\x01", {}),
        (1000.0 + (wrap + 10) / 1e6, 3, b"\x02", {}),
        (1000.0 + 8 * 3600, 4, b"\x03", {}),  # +8 h
    ], start_ms=start_ms)
    recs = list(iter_records(path))
    assert [r["ts_us"] for r in recs] == [wrap - 16, wrap - 6, wrap + 10, 8 * 3600 * 1_000_000]
    assert recs[2]["epoch_ms"] == start_ms + (wrap + 10) // 1000
    assert recs[3]["epoch_ms"] == start_ms + 8 * 3600 * 1000


def test_backward_step_preserved(tmp_path):
    # The RX and TX taps stamp independently; a reordered record (stamped
    # slightly earlier but enqueued later) stays visible as a small backward
    # step instead of being clamped - absolute u64 timestamps need no repair.
    path = write_log(tmp_path, [
        (START_S + 10.0, 1, b"\x01", {}),
        (START_S + 9.98, 2, b"\x02", {}),  # 20 ms backward step (reorder)
        (START_S + 12.0, 3, b"\x03", {}),
    ])
    recs = list(iter_records(path))
    assert [r["ts_us"] for r in recs] == [10_000_000, 9_980_000, 12_000_000]


def test_long_forward_gap_survives(tmp_path):
    # A ~40 min bus silence is a real gap: keep it intact.
    gap_us = 40 * 60 * 1_000_000
    path = write_log(tmp_path, [
        (START_S, 1, b"\x01", {}),
        (START_S + gap_us / 1e6, 2, b"\x02", {}),
    ])
    recs = list(iter_records(path))
    assert [r["ts_us"] for r in recs] == [0, gap_us]


def test_relative_only_file_has_no_epoch(tmp_path):
    path = write_log(tmp_path, [(START_S, 1, b"", {})], start_ms=0)
    rec = list(iter_records(path))[0]
    assert rec["epoch_ms"] is None


def test_torn_trailing_record_ends_stream(tmp_path):
    path = write_log(tmp_path, [(START_S + i / 1e6, i, bytes([i]), {}) for i in range(3)])
    with open(path, "ab") as f:
        f.write(b"\x01\x02\x03")
    assert len(list(iter_records(path))) == 3


def test_bad_header_rejected(tmp_path):
    bad = tmp_path / "bad.bin"
    bad.write_bytes(b"NOTACANLOGFILE" + b"\0" * 64)
    try:
        read_header(bad)
        assert False, "expected ValueError"
    except ValueError as e:
        assert "magic" in str(e)
    short = tmp_path / "short.bin"
    short.write_bytes(b"OICANLOG\x01" + b"\0" * 8)
    try:
        read_header(short)
        assert False, "expected ValueError"
    except ValueError as e:
        assert "truncated" in str(e)
    # v1 files (32-bit timestamps, version byte 0) are rejected, not misread.
    legacy = tmp_path / "legacy.bin"
    legacy.write_bytes(b"OICANLOG" + b"\0" * 16 + b"\x2A\0\0\0" + b"\0" * 8)
    try:
        read_header(legacy)
        assert False, "expected ValueError"
    except ValueError as e:
        assert "version" in str(e)


def touch(path, when):
    import os
    os.utime(path, (when, when))


def test_rotate_deletes_only_old_canlog_files(tmp_path, monkeypatch):
    logdir = tmp_path / "canlog"
    logdir.mkdir()
    active = logdir / "canlog-new.bin"
    active.write_bytes(b"x" * 10)
    oldest = logdir / "canlog-old.bin"
    oldest.write_bytes(b"x" * 10)
    middle = logdir / "canlog-mid.bin"
    middle.write_bytes(b"x" * 10)
    other = logdir / "settings.json"
    other.write_bytes(b"{}")
    touch(oldest, 100)
    touch(middle, 200)
    touch(active, 300)

    def fake_usage(_d):
        free = 100
        if not oldest.exists():
            free = 600
        if not middle.exists():
            free = 5000
        return type("U", (), {"free": free})

    monkeypatch.setattr(canlog.shutil, "disk_usage", fake_usage)
    deleted, ok = rotate_canlogs(logdir, 1000, keep=active)
    assert deleted == ["canlog-old.bin", "canlog-mid.bin"]
    assert ok is True
    assert active.is_file() and other.is_file() and not oldest.exists() and not middle.exists()


def test_rotate_fails_when_no_older_logs_exist(tmp_path, monkeypatch):
    logdir = tmp_path / "canlog"
    logdir.mkdir()
    active = logdir / "canlog-only.bin"
    active.write_bytes(b"x")
    monkeypatch.setattr(canlog.shutil, "disk_usage",
                        lambda _d: type("U", (), {"free": 1}))
    deleted, ok = rotate_canlogs(logdir, 1000, keep=active)
    assert deleted == [] and ok is False and active.is_file()


def test_rotate_noop_when_space_sufficient(tmp_path, monkeypatch):
    logdir = tmp_path / "canlog"
    logdir.mkdir()
    old = logdir / "canlog-old.bin"
    old.write_bytes(b"x")
    monkeypatch.setattr(canlog.shutil, "disk_usage",
                        lambda _d: type("U", (), {"free": 10**9}))
    deleted, ok = rotate_canlogs(logdir, 1000)
    assert deleted == [] and ok is True and old.is_file()


def test_writer_oserror_propagates_and_close_still_closes(tmp_path):
    class Boom:
        def __init__(self):
            self.closed = False
            self.flushed = False

        def write(self, _b):
            raise OSError("disk full")

        def flush(self):
            self.flushed = True

        def close(self):
            self.closed = True

    path = tmp_path / "canlog-boom.bin"
    w = CanlogWriter(path, 500000)
    w.open()
    boom = Boom()
    w._file.close()
    w._file = boom
    try:
        w.append(START_S, 1, b"\x01")
        assert False, "expected OSError"
    except OSError:
        pass
    w.close()
    assert boom.flushed and boom.closed
    try:
        w.append(START_S, 1, b"\x01")
        assert False, "expected RuntimeError"
    except RuntimeError:
        pass


def test_writer_counters_and_double_open(tmp_path):
    path = tmp_path / "canlog-count.bin"
    with CanlogWriter(path, 250000, node_id=7) as w:
        w.append(1000.0, 1, b"\x01\x02")
        w.append(1000.1, 2, b"\x03")
        assert w.frames == 2 and w.bytes == 48
        try:
            w.open()
            assert False, "expected RuntimeError"
        except RuntimeError:
            pass
    assert read_header(path)["bitrate"] == 250000 and read_header(path)["node_id"] == 7


def test_converter_csv_output(tmp_path, capsys):
    path = write_log(tmp_path, [
        (START_S, 0x123, bytes([1, 2]), {}),
        (START_S + 0.25, 0x9, b"\xEE", {"tx": True}),
    ])
    out = tmp_path / "out.csv"
    assert canlog.main([str(path), "-o", str(out)]) == 0
    rows = list(csv.reader(open(out, newline="")))
    assert rows[0] == ["ts_us", "epoch_ms", "id", "direction", "extended", "rtr", "dlc", "data_hex"]
    assert rows[1] == ["0", str(START_MS), "291", "RX", "0", "0", "2", "0102"]
    assert rows[2] == ["250000", str(START_MS + 250), "9", "TX", "0", "0", "1", "ee"]
    captured = capsys.readouterr()
    assert captured.out == ""


def test_converter_rejects_bad_file(tmp_path, capsys):
    bad = tmp_path / "bad.bin"
    bad.write_bytes(b"nope")
    assert canlog.main([str(bad)]) == 2
    assert "canlog2csv" in capsys.readouterr().err


def test_golden_fixture_matches_format():
    # Pins the on-disk bytes both backends must agree on; the C++ suite
    # (test/test_can_raw_logger) reproduces this fixture from the writer.
    raw = GOLDEN_PATH.read_bytes()
    assert raw[: canlog.HEADER_SIZE] == canlog.pack_header(1_797_163_395_000, 500000, 42)
    assert read_header(GOLDEN_PATH) == {"start_epoch_ms": 1_797_163_395_000,
                                        "bitrate": 500000, "node_id": 42}
    recs = list(iter_records(GOLDEN_PATH))
    assert [r["ts_us"] for r in recs] == [0, 12345, 2_000_000]
    assert recs[0]["id"] == 0x123 and recs[0]["dlc"] == 3
    assert recs[0]["data"] == bytes([1, 2, 3])
    assert recs[1]["id"] == 0x1ABCDEF0 and recs[1]["extended"] and recs[1]["tx"]
    assert recs[1]["data"] == bytes(range(8))
    assert recs[2]["id"] == 0x7FF and recs[2]["rtr"] and recs[2]["dlc"] == 0
    assert recs[0]["epoch_ms"] == 1_797_163_395_000
    assert recs[2]["epoch_ms"] == 1_797_163_395_000 + 2_000