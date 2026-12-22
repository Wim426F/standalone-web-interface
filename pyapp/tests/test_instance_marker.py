"""Startup single-instance behavior: heads-up, and reusing a live instance."""

import http.server
import threading
import webbrowser

import pytest

from openinverter_web.cli import _warn_if_already_running, _write_instance_marker, _remove_instance_marker, main
from openinverter_web.storage import Storage


class _OkHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.end_headers()

    def log_message(self, fmt, *args):
        pass


def test_warns_when_marker_points_at_a_live_server(tmp_path, capsys):
    httpd = http.server.HTTPServer(("127.0.0.1", 0), _OkHandler)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    try:
        storage = Storage(tmp_path / "appdata")
        _write_instance_marker(storage, "127.0.0.1", port)
        _warn_if_already_running(storage)
        assert "already running" in capsys.readouterr().out
    finally:
        httpd.shutdown()


def test_silent_when_no_marker(tmp_path, capsys):
    storage = Storage(tmp_path / "appdata")
    _warn_if_already_running(storage)
    assert capsys.readouterr().out == ""


def test_silent_when_marker_is_stale(tmp_path, capsys):
    storage = Storage(tmp_path / "appdata")
    _write_instance_marker(storage, "127.0.0.1", 1)  # nothing listens on port 1
    _warn_if_already_running(storage)
    assert capsys.readouterr().out == ""


def test_remove_marker_is_idempotent(tmp_path):
    storage = Storage(tmp_path / "appdata")
    _remove_instance_marker(storage)  # no marker yet — must not raise
    _write_instance_marker(storage, "127.0.0.1", 1234)
    assert storage.instance_marker_path.exists()
    _remove_instance_marker(storage)
    assert not storage.instance_marker_path.exists()


def test_main_reuses_running_instance(tmp_path, capsys):
    httpd = http.server.HTTPServer(("127.0.0.1", 0), _OkHandler)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    try:
        data_dir = tmp_path / "appdata"
        _write_instance_marker(Storage(data_dir), "127.0.0.1", port)
        with pytest.raises(SystemExit) as exc:
            main(["--data-dir", str(data_dir), "--no-browser"])
        assert exc.value.code == 0
        out = capsys.readouterr().out
        assert "already running" in out and "http://127.0.0.1:%d/" % port in out
    finally:
        httpd.shutdown()


def test_main_opens_browser_at_running_instance(tmp_path, capsys, monkeypatch):
    httpd = http.server.HTTPServer(("127.0.0.1", 0), _OkHandler)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    opened = []
    monkeypatch.setattr(webbrowser, "open", opened.append)
    try:
        data_dir = tmp_path / "appdata"
        _write_instance_marker(Storage(data_dir), "127.0.0.1", port)
        with pytest.raises(SystemExit) as exc:
            main(["--data-dir", str(data_dir)])
        assert exc.value.code == 0
        assert opened == ["http://127.0.0.1:%d/" % port]
    finally:
        httpd.shutdown()
