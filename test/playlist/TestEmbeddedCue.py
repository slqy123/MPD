# SPDX-License-Identifier: GPL-2.0-or-later
"""Run MPD with an isolated database, Unix socket and generated FLAC files."""

import os
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from pathlib import Path

mpd, flac, metaflac = sys.argv[1:]


def cue(label, filename="disc.flac"):
    return f'''FILE "{filename}" WAVE
  TRACK 01 AUDIO
    TITLE "{label} One"
    INDEX 01 00:00:00
  TRACK 02 AUDIO
    TITLE "{label} Two"
    INDEX 00 00:02:00
    INDEX 01 00:03:00
'''


@contextmanager
def server(root, text=True, native=True):
    config = root / "mpd.conf"
    address = root / "socket"
    config.write_text(f'''music_directory "{root}/music"
db_file "{root}/db"
bind_to_address "{address}"
audio_output {{
    type "null"
    name "silent"
}}
playlist_plugin {{
    name "embcue"
    as_directory "{"yes" if text else "no"}"
}}
playlist_plugin {{
    name "flac"
    as_directory "{"yes" if native else "no"}"
}}
''')
    with (
        (root / "log").open("w") as log,
        subprocess.Popen(
            [mpd, "--no-daemon", "--stderr", "--verbose", config], stderr=log
        ) as process,
    ):
        try:
            with socket.socket(socket.AF_UNIX) as client:
                client.settimeout(5)
                deadline = time.monotonic() + 5
                while True:
                    try:
                        client.connect(str(address))
                        break
                    except (FileNotFoundError, ConnectionRefusedError):
                        if process.poll() is not None or time.monotonic() > deadline:
                            raise RuntimeError((root / "log").read_text())
                        time.sleep(0.02)

                with client.makefile("r", encoding="utf-8") as response:
                    assert response.readline().startswith("OK MPD ")

                    def command(request):
                        client.sendall((request + "\n").encode())
                        lines = []
                        for line in response:
                            if line == "OK\n":
                                return lines
                            if line.startswith("ACK "):
                                raise RuntimeError(line)
                            lines.append(line.rstrip("\n"))
                        raise RuntimeError("MPD disconnected")

                    def wait(request=None):
                        if request:
                            command(request)
                        while any(
                            s.startswith("updating_db:") for s in command("status")
                        ):
                            time.sleep(0.01)

                    wait()
                    yield command, wait
        finally:
            process.terminate()


def titles(rows):
    return [s for s in rows if s.startswith("Title: ")]


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    music = root / "music"
    audio = music / "album"
    sidecars = music / "cues"
    audio.mkdir(parents=True)
    sidecars.mkdir()
    plain = audio / "plain.flac"
    disc = audio / "disc.flac"
    subprocess.run(
        [
            flac,
            "--silent",
            "--force-raw-format",
            "--endian=little",
            "--sign=signed",
            "--channels=2",
            "--bps=16",
            "--sample-rate=44100",
            "-o",
            plain,
            "-",
        ],
        input=bytes(44100 * 4 * 6),
        check=True,
    )
    disc.write_bytes(plain.read_bytes())
    sheet = root / "test.cue"
    sheet.write_text(cue("Native"))
    subprocess.run([metaflac, f"--import-cuesheet-from={sheet}", disc], check=True)
    sheet.write_text(cue("Text"))
    subprocess.run(
        [metaflac, f"--set-tag-from-file=CUESHEET={sheet}", disc], check=True
    )

    external = sidecars / "unrelated.utf8.cue"
    old = sidecars / "unrelated.cue"
    old.write_text(cue("Old", "../album/disc.flac"))
    external.write_text(cue("External", "../album/disc.flac"))
    with server(root) as (command, wait):
        rows = command("listallinfo")
        assert titles(rows) == ["Title: External One", "Title: External Two"], rows
        assert "file: album/plain.flac" in rows
        assert "directory: album/disc.flac" not in rows
        assert "playlist: album/disc.flac" not in rows
        assert "Range: 0.000-3.000" in rows
        assert rows.count("RealUri: ../../album/disc.flac") == 2, rows
        wait("update album")
        assert command("listallinfo") == rows

    with server(root) as (command, wait):
        assert command("listallinfo") == rows
        wait("update album")
        assert "scanning playlist" not in (root / "log").read_text()
        external.unlink()
        wait("update cues/unrelated.utf8.cue")
        assert titles(command("listallinfo")) == ["Title: Old One", "Title: Old Two"]
        external.write_text(cue("External", str(disc)))
        wait("update cues/unrelated.utf8.cue")
        assert titles(command("listallinfo")) == [
            "Title: External One",
            "Title: External Two",
        ]
        external.unlink()
        wait("update cues")
        old.unlink()
        wait("update cues/unrelated.cue")
        rows = command("listallinfo")
        assert titles(rows) == ["Title: Text One", "Title: Text Two"], rows
        assert rows.count("RealUri: ../disc.flac") == 2, rows
        assert not any(s.startswith("playlist: album/disc.flac/track") for s in rows)
        external.write_text(cue("Missing", "missing.flac"))
        wait("update cues")
        assert titles(command("listallinfo")) == titles(rows)
        external.write_text(
            cue("Broken", "../album/disc.flac").replace("00:03:00", "00:00:00")
        )
        wait("rescan cues/unrelated.utf8.cue")
        assert titles(command("listallinfo")) == titles(rows)
        wait("rescan album/plain.flac")
        assert 'scanning playlist "album/plain.flac"' in (root / "log").read_text()

    with server(root, text=False) as (command, wait):
        wait("update album")
        rows = command("listallinfo album/disc.flac")
        assert not titles(rows)
        assert [s for s in rows if s.startswith("Range:")] == [
            "Range: 0.000-3.000",
            "Range: 3.000-6.000",
        ], rows

    with server(root, native=False, text=False) as (command, wait):
        wait("update album/disc.flac")
        assert "file: album/disc.flac" in command("listallinfo album")

    with server(root, native=False) as (command, wait):
        wait("update album")
        assert titles(command("listallinfo album")) == [
            "Title: Text One",
            "Title: Text Two",
        ]
        mtime = disc.stat().st_mtime + 10
        subprocess.run([metaflac, "--remove-tag=CUESHEET", disc], check=True)
        os.utime(disc, (mtime, mtime))
        wait("update album/disc.flac")
        assert "file: album/disc.flac" in command("listallinfo album")

    # A malformed text index must not mask a usable native block.
    sheet.write_text(cue("Broken").replace("00:03:00", "00:00:00"))
    subprocess.run(
        [metaflac, f"--set-tag-from-file=CUESHEET={sheet}", disc], check=True
    )
    with server(root) as (command, wait):
        wait("rescan album/disc.flac")
        rows = command("listallinfo album/disc.flac")
        assert not titles(rows) and "Range: 3.000-6.000" in rows, rows

        # A legacy-encoded FILE name must produce a protocol error and
        # leave the connection usable for the next command.
        invalid = sidecars / "legacy.cue"
        invalid.write_bytes(cue("Legacy", "n°1.flac").encode("cp1252"))
        wait("update cues/legacy.cue")
        assert "cues/legacy.cue: Invalid UTF-8 on line 1" in (root / "log").read_text()
        for request in ("listplaylist", "listplaylistinfo"):
            try:
                command(f"{request} cues/legacy.cue")
            except RuntimeError as exc:
                assert "Invalid UTF-8 on line 1" in str(exc), exc
            else:
                raise AssertionError("Invalid playlist URI accepted")
            command("ping")

        # Drop a partially read sheet as a unit, even if earlier tracks
        # have already been emitted by the parser.
        invalid.write_bytes(
            cue("Valid", "../album/plain.flac").encode()
            + b'  TRACK 03 AUDIO\n    TITLE "n\xb01"\n    INDEX 01 00:04:00\n'
        )
        wait("rescan cues/legacy.cue")
        assert "cues/legacy.cue: Invalid UTF-8 on line 10" in (root / "log").read_text()
        assert not any("legacy.cue/track" in s for s in command("listallinfo"))

        bad_name = os.fsencode(sidecars) + b"/bad-\xb0.flac"
        with open(bad_name, "xb"):
            pass
        wait("update cues")
        log = (root / "log").read_text()
        assert "Skipping invalid UTF-8" in log and "bad-" in log, log
        assert "file: album/plain.flac" in command("listallinfo")


# Removing a playlist without any tracks must still save the database.
for update in ("update cues/empty.cue", "update cues"):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        sidecars = root / "music" / "cues"
        sidecars.mkdir(parents=True)
        (sidecars / "empty.cue").touch()
        playlist = "playlist: cues/empty.cue"
        with server(root) as (command, wait):
            assert playlist in command("listallinfo")
            (sidecars / ".mpdignore").write_text("empty.cue\n")
            wait(update)
            assert playlist not in command("listallinfo")

        with server(root) as (command, wait):
            assert playlist not in command("listallinfo")
