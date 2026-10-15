#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Bounded QSPI MMIO/async SPI1 fixture; not Apollo firmware evidence."""
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib


def exact(sock, n):
    data = b""
    while len(data) < n:
        part = sock.recv(n - len(data))
        assert part, "unexpected EOF"
        data += part
    return data


def record(raw, kind, result=0):
    out = bytearray(raw)
    out[4], out[5] = kind, result
    out[60:] = struct.pack("<I", zlib.crc32(out[:60]))
    return out


def main(binary):
    with tempfile.TemporaryDirectory() as directory:
        path = directory + "/spi"
        process = subprocess.Popen([binary, "-M", "KIT_AURIX_TC397B_TRB", "-S",
            "-d", "guest_errors", "-display", "none", "-serial", "null", "-serial", "null", "-serial", "null",
            "-chardev", f"socket,id=spi,path={path},server=on,wait=off",
            "-global", "tc397-qspi.chardev=spi", "-qtest", "stdio"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            text=True)
        try:
            for _ in range(100):
                if os.path.exists(path):
                    break
                time.sleep(.02)
            peer = socket.socket(socket.AF_UNIX)
            peer.settimeout(2)
            peer.connect(path)
            def cmd(text):
                process.stdin.write(text + "\n")
                process.stdin.flush()
                answer = process.stdout.readline().strip()
                assert answer.startswith("OK"), answer
                return answer.split()[1:]
            def write(offset, value):
                cmd(f"writel {0xf0001c00 + offset:#x} {value:#x}")
            def read(offset):
                return int(cmd(f"readl {0xf0001c00 + offset:#x}")[0], 0)
            hello = exact(peer, 64)
            assert hello[:5] == b"SPI1\x01"
            ready = record(hello, 2)
            peer.sendall(ready[:11]); peer.sendall(ready[11:])
            time.sleep(.02)
            write(0, 0); write(0x10, 1 << 24)
            write(0x20, 24 | (1 << 6) | (1 << 8) | (1 << 10) | (1 << 12))
            write(0x48, 1 << 16); write(0x14, 0x7ff)
            write(0x60, (1 << 21) | (7 << 23) | 1)
            write(0x64, 0xa5)
            transfer = exact(peer, 64)
            assert transfer[4] == 3 and transfer[6:8] == bytes([3, 1])
            assert transfer[28] == 0xa5 and struct.unpack_from("<I", transfer, 20)[0] == 1000000
            assert read(0x40) >> 28 == 4  # MMIO remains responsive while remote is pending.
            response = record(transfer, 4)
            response[28] = 0x5a
            response = record(response, 4)
            peer.sendall(response)
            time.sleep(.02)
            assert read(0x40) & (1 << 10), hex(read(0x40))
            assert read(0x90) == 0x5a
            write(0x54, 0x7ff)
            assert not read(0x40) & 0x7ff
            # Duplicate completion must not enqueue a second word.
            peer.sendall(response); time.sleep(.02)
            assert not read(0x40) & (7 << 19)
            assert read(0x90) == 0xffffffff
            assert read(0x40) & 64
            write(0x54, 0x7ff)
            # Unsupported word length signals configuration error without wire traffic.
            write(0x60, (1 << 21) | (15 << 23) | 1); write(0x64, 1)
            assert read(0x40) & 2
            write(0x54, 0x7ff)
            # Reset generation discards completion from the old in-flight transaction.
            write(0x60, (1 << 21) | (7 << 23) | 1); write(0x64, 2)
            old = exact(peer, 64)
            write(0x10, (1 << 24) | (3 << 30))
            hello = exact(peer, 64)
            peer.sendall(record(old, 4)); peer.sendall(record(hello, 2))
            time.sleep(.02)
            assert not read(0x40) & (7 << 19)
            # Slave reset cancels CS and faults the guest without blocking MMIO.
            write(0x60, (1 << 21) | (7 << 23)); write(0x64, 3)
            pending = exact(peer, 64)
            cancel = bytearray(64)
            cancel[:4] = b"SPI1"
            cancel[8:20] = pending[8:20]
            peer.sendall(record(cancel, 5, 1))
            hello = exact(peer, 64)
            assert hello[4] == 1 and hello[8:16] != pending[8:16]
            assert read(0x40) & 128
            assert not read(0x40) >> 28
            peer.sendall(record(pending, 4)); peer.sendall(record(hello, 2))
            time.sleep(.02)
            assert not read(0x40) & (7 << 19)
            write(0x54, 0x7ff)
            # A paused peer cannot keep the guest busy forever: wall-clock watchdog.
            cmd("writel 0xf00380f8 0x02000000")  # Clear the latched error SRC.
            write(0x60, (1 << 21) | (7 << 23)); write(0x64, 4)
            paused = exact(peer, 64)
            started = time.monotonic()
            hello = exact(peer, 64)  # No COMPLETE; watchdog sends a fresh HELLO.
            elapsed = time.monotonic() - started
            assert .8 <= elapsed < 2
            assert hello[4] == 1 and hello[8:16] != paused[8:16]
            assert read(0x40) & 128 and not read(0x40) >> 28
            assert int(cmd("readl 0xf00380f8")[0], 0) & (1 << 24)
            peer.sendall(record(paused, 4)); peer.sendall(record(hello, 2))
            time.sleep(.02)
            assert not read(0x40) & (7 << 19)
            write(0x54, 0x7ff)
            print("PASS: paused peer watchdog, error SRC IRQ, new generation, stale completion")
            # A corrupt record must not modify RX data and must renegotiate.
            write(0x60, (1 << 21) | (7 << 23)); write(0x64, 5)
            malformed = exact(peer, 64)
            corrupt = record(malformed, 4)
            corrupt[60] ^= 1
            peer.sendall(corrupt)
            hello = exact(peer, 64)
            assert hello[4] == 1 and hello[8:16] != malformed[8:16]
            assert read(0x40) & 2 and not read(0x40) & (7 << 19)
            peer.sendall(record(hello, 2)); time.sleep(.02)
            write(0x54, 0x7ff)
            print("PASS: malformed CRC rejects data and renegotiates")
            # Disconnect while CS is active then reconnect with a stale reply.
            write(0x60, (1 << 21) | (7 << 23)); write(0x64, 6)
            disconnected = exact(peer, 64)
            peer.close(); time.sleep(.02)
            assert read(0x40) & 128 and not read(0x40) >> 28
            peer = socket.socket(socket.AF_UNIX)
            peer.settimeout(2)
            peer.connect(path)
            hello = exact(peer, 64)
            assert hello[4] == 1 and hello[8:16] != disconnected[8:16]
            peer.sendall(record(disconnected, 4)); peer.sendall(record(hello, 2))
            time.sleep(.02)
            assert not read(0x40) & (7 << 19)
            write(0x54, 0x7ff)
            # New connection must still complete real data after the stale record.
            write(0x60, (1 << 21) | (7 << 23) | 1); write(0x64, 7)
            resumed = exact(peer, 64)
            response = record(resumed, 4)
            response[28] = 0x79
            peer.sendall(record(response, 4)); time.sleep(.02)
            assert read(0x90) == 0x79
            write(0x54, 0x7ff)
            print("PASS: disconnect abort, reconnect generation, stale reply rejection, resumed data")
            # Four hardware FIFO entries, including BACON, cannot be silently enlarged.
            write(0x10, 0)
            for i in range(5):
                write(0x64, i)
            assert read(0x40) & 8
            assert (read(0x40) >> 16) & 7 == 4
            print("PASS: QSPI async full-duplex, split record, flags, duplicate, reset/CANCEL, FIFO overflow")
            peer.close()
        finally:
            process.terminate()
            process.wait(timeout=5)


if __name__ == "__main__":
    main(sys.argv[1])
