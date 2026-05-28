#!/usr/bin/env python3
"""
host_capture.py — receive PCAP frames from the XIAO ESP32-S3 sniffer
firmware over USB-Serial-JTAG and either write them to a .pcap file or
pipe them into Wireshark for live display.

Wire format (see firmware/src/pcap.c):
    [boot]   24 bytes: pcap global header (LinkType 105)
    [frame]   4 bytes: sync marker 0xA1B2C3D4 (LE)
             16 bytes: pcap record header (ts_sec, ts_usec, incl_len, orig_len)
              N bytes: raw 802.11 frame, N == incl_len

The firmware ships a global header on boot, but to stay robust when this
script is started *after* the device booted we always write our own global
header to the output. If we happen to receive the firmware's copy, the
parser disambiguates by peeking at the bytes immediately after the sync
marker and skips it.
"""
from __future__ import annotations

import argparse
import os
import platform
import shutil
import signal
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import BinaryIO, Optional

import serial  # pyserial

WIRE_SYNC      = b"\xd4\xc3\xb2\xa1"          # 0xA1B2C3D4 little-endian
GLOBAL_HEADER  = struct.pack("<IHHIIII",
                             0xa1b2c3d4, 2, 4, 0, 0, 2500, 105)
REC_HDR_SIZE   = 16
MAX_FRAME_LEN  = 65535                        # sanity cap for resync


# ----------------------------- Wire parser -----------------------------------

class FrameSink:
    """Anything that accepts (rec_hdr_bytes, frame_bytes)."""

    def write_global_header(self) -> None: ...
    def write_record(self, rec_hdr: bytes, frame: bytes) -> None: ...
    def close(self) -> None: ...


class Stats:
    def __init__(self) -> None:
        self.probe = 0
        self.awdl  = 0
        self.bytes = 0
        self.start = time.monotonic()

    def update(self, frame: bytes) -> None:
        self.bytes += len(frame)
        if len(frame) < 2:
            return
        fc = frame[0] | (frame[1] << 8)
        ftype   = (fc >> 2) & 0x03
        subtype = (fc >> 4) & 0x0F
        if ftype != 0:
            return
        if subtype == 4:
            self.probe += 1
        elif subtype == 13 and len(frame) >= 28:
            # Vendor-specific Action with Apple OUI = AWDL.
            if frame[24] == 0x7F and frame[25:28] == b"\x00\x17\xf2":
                self.awdl += 1


def parse_stream(ser: serial.Serial,
                 sink: FrameSink,
                 stats: Stats,
                 stop_event: threading.Event) -> None:
    """Read forever from `ser`, deliver each record to `sink`.

    Implementation notes:
      * We accumulate bytes in a single bytearray, then scan for the sync
        marker. Resync after USB stalls is therefore free — we just keep
        scanning until WIRE_SYNC reappears.
      * Right after each sync, we peek at the next 4 bytes. If they look
        like a pcap global-header continuation (version_major=2,
        version_minor=4), we assume this is the firmware's boot-time copy
        and skip 24 bytes total. This is heuristic but very unlikely to
        false-match: a record's ts_sec field would have to equal 0x00040002
        exactly (i.e. uptime ~3 days when first frame fires).
    """
    buf = bytearray()
    sink.write_global_header()

    while not stop_event.is_set():
        chunk = ser.read(4096)
        if chunk:
            buf.extend(chunk)

        # Try to consume as many complete records as we have.
        while True:
            idx = buf.find(WIRE_SYNC)
            if idx < 0:
                # Keep last 3 bytes in case sync straddles the next read.
                if len(buf) > 3:
                    del buf[:-3]
                break
            if idx > 0:
                del buf[:idx]  # discard noise before the sync

            # Need at least: 4 (sync) + 4 (peek for global-header check)
            if len(buf) < 8:
                break

            # Disambiguate firmware's boot-time global header.
            # After the sync, a global header would have: ver_major=2 (LE 02 00),
            # ver_minor=4 (LE 04 00). That's bytes[4..8] == b"\x02\x00\x04\x00".
            if bytes(buf[4:8]) == b"\x02\x00\x04\x00":
                if len(buf) < 24:
                    break  # wait for the full 24-byte global header
                del buf[:24]   # consume and discard — we wrote our own
                continue

            # Treat as record: need 4 + 16 = 20 bytes for the header.
            if len(buf) < 4 + REC_HDR_SIZE:
                break
            rec_hdr = bytes(buf[4:4 + REC_HDR_SIZE])
            _ts_sec, _ts_usec, incl_len, _orig_len = struct.unpack(
                "<IIII", rec_hdr)

            if incl_len > MAX_FRAME_LEN:
                # Definitely corrupt — drop the sync and resync from next byte.
                del buf[:1]
                continue

            total = 4 + REC_HDR_SIZE + incl_len
            if len(buf) < total:
                break

            frame = bytes(buf[4 + REC_HDR_SIZE:total])
            del buf[:total]

            sink.write_record(rec_hdr, frame)
            stats.update(frame)


# ------------------------------ Sinks ---------------------------------------

class FileSink(FrameSink):
    def __init__(self, fp: BinaryIO) -> None:
        self.fp = fp

    def write_global_header(self) -> None:
        self.fp.write(GLOBAL_HEADER)
        self.fp.flush()

    def write_record(self, rec_hdr: bytes, frame: bytes) -> None:
        self.fp.write(rec_hdr)
        self.fp.write(frame)

    def close(self) -> None:
        try:
            self.fp.flush()
            self.fp.close()
        except Exception:
            pass


class TeeSink(FrameSink):
    """Forward every record to multiple sinks (e.g. live pipe + on-disk)."""
    def __init__(self, *children: FrameSink) -> None:
        self.children = children

    def write_global_header(self) -> None:
        for c in self.children:
            c.write_global_header()

    def write_record(self, rec_hdr: bytes, frame: bytes) -> None:
        for c in self.children:
            try:
                c.write_record(rec_hdr, frame)
            except (BrokenPipeError, OSError):
                # If Wireshark exits we don't want to take the archive down.
                pass

    def close(self) -> None:
        for c in self.children:
            c.close()


# ----------------------------- Live plumbing --------------------------------

class LivePipePosix:
    """Create a FIFO at /tmp/xiao_sniffer.pcap, hand it to Wireshark."""

    def __init__(self, path: str, wireshark_path: Optional[str]) -> None:
        self.path = path
        self.wireshark = wireshark_path or shutil.which("wireshark")
        self.proc: Optional[subprocess.Popen] = None
        self.fp: Optional[BinaryIO] = None

    def open(self) -> BinaryIO:
        if os.path.exists(self.path):
            os.remove(self.path)
        os.mkfifo(self.path, 0o600)
        if self.wireshark:
            # Wireshark will block on opening the FIFO read end until we
            # write — fine, we open the write end below.
            self.proc = subprocess.Popen(
                [self.wireshark, "-k", "-i", self.path],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )
            print(f"[live] launched Wireshark (pid {self.proc.pid}) on {self.path}",
                  file=sys.stderr)
        else:
            print(f"[live] Wireshark not found in PATH. Run manually:\n"
                  f"       wireshark -k -i {self.path}", file=sys.stderr)
        # Open write end. mkfifo's write end blocks until a reader connects;
        # we must open it *after* spawning Wireshark.
        self.fp = open(self.path, "wb", buffering=0)
        return self.fp

    def close(self) -> None:
        try:
            if self.fp:
                self.fp.close()
        except Exception:
            pass
        try:
            if self.proc and self.proc.poll() is None:
                self.proc.terminate()
        except Exception:
            pass
        try:
            if os.path.exists(self.path):
                os.remove(self.path)
        except Exception:
            pass


class LivePipeWindows:
    """Create \\.\\pipe\\xiao_sniffer using pywin32 and launch Wireshark."""

    def __init__(self, name: str, wireshark_path: Optional[str]) -> None:
        self.name = name
        self.pipe_path = rf"\\.\pipe\{name}"
        self.wireshark = wireshark_path or _find_wireshark_windows()
        self.proc: Optional[subprocess.Popen] = None
        self.handle = None
        self.fp: Optional[BinaryIO] = None

    def open(self) -> BinaryIO:
        try:
            import win32pipe       # type: ignore
            import win32file       # type: ignore
            import msvcrt          # type: ignore
        except ImportError:
            raise SystemExit(
                "Live mode on Windows requires pywin32.\n"
                "  pip install pywin32\n"
                "Or run without --live and open the resulting .pcap in Wireshark.")

        # PIPE_ACCESS_OUTBOUND: we're the writer; Wireshark is the reader.
        self.handle = win32pipe.CreateNamedPipe(
            self.pipe_path,
            win32pipe.PIPE_ACCESS_OUTBOUND,
            win32pipe.PIPE_TYPE_BYTE | win32pipe.PIPE_WAIT,
            1,                         # max instances
            65536, 65536,              # out/in buffer
            0,                         # default timeout
            None,                      # security
        )

        if self.wireshark:
            self.proc = subprocess.Popen(
                [self.wireshark, "-k", "-i", self.pipe_path],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )
            print(f"[live] launched Wireshark (pid {self.proc.pid}) on {self.pipe_path}",
                  file=sys.stderr)
        else:
            print(f"[live] Wireshark not found. In Wireshark, Capture →\n"
                  f"       Manage Interfaces → Pipes → add: {self.pipe_path}",
                  file=sys.stderr)

        # Block until Wireshark connects as the reader.
        win32pipe.ConnectNamedPipe(self.handle, None)

        # Wrap the Win32 handle as a Python file-like object.
        fd = msvcrt.open_osfhandle(int(self.handle), 0)
        self.fp = os.fdopen(fd, "wb", buffering=0)
        return self.fp

    def close(self) -> None:
        try:
            if self.fp:
                self.fp.close()
        except Exception:
            pass
        try:
            if self.proc and self.proc.poll() is None:
                self.proc.terminate()
        except Exception:
            pass


def _find_wireshark_windows() -> Optional[str]:
    for candidate in (
        r"C:\Program Files\Wireshark\Wireshark.exe",
        r"C:\Program Files (x86)\Wireshark\Wireshark.exe",
    ):
        if os.path.isfile(candidate):
            return candidate
    return shutil.which("wireshark") or shutil.which("Wireshark.exe")


# --------------------------------- CLI --------------------------------------

def stats_printer(stats: Stats, stop_event: threading.Event) -> None:
    while not stop_event.is_set():
        elapsed = max(0.001, time.monotonic() - stats.start)
        total = stats.probe + stats.awdl
        rate = total / elapsed
        sys.stderr.write(
            f"\r[{elapsed:6.1f}s] Probe: {stats.probe:<6}  "
            f"AWDL: {stats.awdl:<5}  Bytes: {stats.bytes:<8}  "
            f"Rate: {rate:6.1f} fps"
        )
        sys.stderr.flush()
        stop_event.wait(1.0)
    sys.stderr.write("\n")


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", required=True,
                   help="Serial port (COM3, /dev/ttyACM0, /dev/cu.usbmodem...)")
    p.add_argument("--output", help="Write a .pcap file (offline mode default sink)")
    p.add_argument("--live", action="store_true",
                   help="Stream into a named pipe and launch Wireshark")
    p.add_argument("--wireshark-path", help="Path to wireshark executable")
    p.add_argument("--duration", type=float,
                   help="Stop after N seconds (default: run until Ctrl+C)")
    p.add_argument("--quiet", action="store_true",
                   help="Suppress the live stats line")
    p.add_argument("--baud", type=int, default=115200,
                   help="Serial baud (USB-CDC ignores this but pyserial requires it)")
    args = p.parse_args()

    if not args.live and not args.output:
        # Same default as `--output capture.pcap` so a bare `--port COMx`
        # produces a usable artefact.
        args.output = "capture.pcap"

    # Open serial first — a missing port should fail before we mkfifo etc.
    ser = serial.Serial(args.port, args.baud, timeout=0.2)

    # Compose sinks.
    sinks: list[FrameSink] = []
    live_handle = None
    if args.live:
        if platform.system() == "Windows":
            live_handle = LivePipeWindows("xiao_sniffer", args.wireshark_path)
        else:
            live_handle = LivePipePosix("/tmp/xiao_sniffer.pcap",
                                        args.wireshark_path)
        sinks.append(FileSink(live_handle.open()))
    if args.output:
        sinks.append(FileSink(open(args.output, "wb", buffering=0)))

    sink: FrameSink = sinks[0] if len(sinks) == 1 else TeeSink(*sinks)

    stats = Stats()
    stop_event = threading.Event()

    stats_thread: Optional[threading.Thread] = None
    if not args.quiet:
        stats_thread = threading.Thread(
            target=stats_printer, args=(stats, stop_event), daemon=True)
        stats_thread.start()

    def shutdown(signum, frame):  # noqa: ARG001
        stop_event.set()
    signal.signal(signal.SIGINT, shutdown)
    signal.signal(signal.SIGTERM, shutdown)

    duration_thread: Optional[threading.Thread] = None
    if args.duration:
        def stop_after():
            stop_event.wait(args.duration)
            stop_event.set()
        duration_thread = threading.Thread(target=stop_after, daemon=True)
        duration_thread.start()

    try:
        parse_stream(ser, sink, stats, stop_event)
    finally:
        stop_event.set()
        try:
            ser.close()
        except Exception:
            pass
        sink.close()
        if live_handle:
            live_handle.close()
        if stats_thread:
            stats_thread.join(timeout=1.5)

    return 0


if __name__ == "__main__":
    sys.exit(main())
