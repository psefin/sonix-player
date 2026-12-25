"""Loopback SlimProto smoke test using deterministic non-musical samples."""
from pathlib import Path
import socket
import struct
import subprocess
import signal
import sys

binary = Path(__file__).resolve().parents[2] / "sonix-player/sonix-squeezelite"


def command():
    if "--mips" in sys.argv:
        return ["qemu-mipsel-static", "-L", binary.parent / "rockbox-toolchain/mipsel-rockbox-linux-gnu/sysroot",
                binary.parent / "build_target/sonix-squeezelite"]
    return [binary]


def listener():
    sock = socket.socket()
    sock.bind(("127.0.0.1", 0))
    sock.listen()
    sock.settimeout(4)
    return sock


def send(sock, payload):
    sock.sendall(struct.pack(">H", len(payload)) + payload)


def exact(sock, size):
    data = bytearray()
    while len(data) < size:
        part = sock.recv(size - len(data))
        assert part, "SlimProto disconnected"
        data.extend(part)
    return bytes(data)


def wait_for(sock, opcode, prefix=b""):
    while True:
        name, size = struct.unpack(">4sI", exact(sock, 8))
        data = exact(sock, size)
        if name == opcode and data.startswith(prefix):
            return data


def check(code, hz, mode=b"1", volume=True, codec=b"p", threshold=0, expect_event=None):
    payload = struct.pack("<hh", 256, -256) * 16384
    if codec == b"f":
        payload = subprocess.run(["flac", "-s", "-c", "--force-raw-format", "--channels=2",
                                  "--bps=16", "--sample-rate=" + str(hz), "--endian=little",
                                  "--sign=signed", "-"], input=payload, stdout=subprocess.PIPE, check=True).stdout
    with listener() as slim, listener() as http:
        proc = subprocess.Popen([*command(), "-b", "1024:3072", "-s", "127.0.0.1:%d" % slim.getsockname()[1],
                                 "-o", "-", "-a", "32", "-r", "44100,48000,88200,96000,176400,192000", "-c", "pcm,flac",
                                 "-m", "02:00:00:00:00:01"], stdout=subprocess.PIPE)
        try:
            signal.alarm(8)
            with slim.accept()[0] as conn:
                conn.settimeout(3)
                caps = wait_for(conn, b"HELO")
                assert b"pcm" in caps and b"flc" in caps
                send(conn, b"aude\x01\x01")
                if volume == "mute":
                    send(conn, b"audg" + bytes(8) + b"\x01" + bytes(9))
                elif volume:
                    send(conn, b"audg" + bytes(18))
                send(conn, b"strms" + mode + codec + b"1" + code + b"21\x01\x00\x000" + bytes([0, threshold]) + bytes(5)
                     + struct.pack(">H", http.getsockname()[1]) + socket.inet_aton("127.0.0.1")
                     + b"GET / HTTP/1.0\r\n\r\n")
                with http.accept()[0] as stream:
                    stream.recv(1024)
                    stream.sendall(b"HTTP/1.0 200 OK\r\nContent-Length: %d\r\n\r\n" % len(payload) + payload)
                    if expect_event:
                        for _ in range(25):
                            event, count = struct.unpack("<II", proc.stdout.read(8))
                            assert count == 0
                            if event == expect_event:
                                print("Status OK", hex(event))
                                return
                        raise AssertionError(hex(event))
                    if threshold:
                        # Keep the HTTP connection open until playback actually starts.
                        wait_for(conn, b"STAT", b"STMs")
                    if mode in (b"2", b"3"):
                        wait_for(conn, b"RESP")
                        send(conn, b"cont" + bytes(5))
                    if mode in (b"0", b"2"):
                        wait_for(conn, b"STAT", b"STMl")
                        send(conn, b"strmu" + bytes(23))
                total = 0
                for _ in range(100):
                    rate, count = struct.unpack("<II", proc.stdout.read(8))
                    count &= 0xffff
                    assert count <= 2048
                    if count:
                        assert rate == hz
                        data = proc.stdout.read(count * 8)
                        expected = struct.pack("<ii", 256 << 16, -256 << 16)
                        assert data == (bytes(8) if volume == "mute" else expected) * count
                        total += count
                    elif total:
                        break
                assert total == 16384, total
                print(hz, total, "frames OK", mode, volume, codec, threshold, flush=True)
        finally:
            signal.alarm(0)
            proc.kill()
            proc.wait()


def refused():
    # A successful HELO must not conceal a failed second (audio) connection.
    with listener() as slim, socket.socket() as closed:
        closed.bind(("127.0.0.1", 0))
        port = closed.getsockname()[1]
        proc = subprocess.Popen([*command(), "-s", "127.0.0.1:%d" % slim.getsockname()[1],
                                 "-o", "-", "-c", "pcm,flac", "-m", "02:00:00:00:00:01"], stdout=subprocess.PIPE)
        try:
            signal.alarm(15)
            with slim.accept()[0] as conn:
                conn.settimeout(3)
                wait_for(conn, b"HELO")
                send(conn, b"strms1p1321\x01\x00\x000" + bytes(7) + struct.pack(">H", port)
                     + socket.inet_aton("127.0.0.1") + b"GET / HTTP/1.0\r\n\r\n")
                for _ in range(270):
                    status, count = struct.unpack("<II", proc.stdout.read(8))
                    assert count == 0
                    if status == 0x80060000 | port:
                        print("Audio TCP refusal reported", port)
                        return
                raise AssertionError(hex(status))
        finally:
            signal.alarm(0)
            proc.kill()
            proc.wait()


if __name__ == "__main__":
    signal.signal(signal.SIGALRM, lambda *_: signal.raise_signal(signal.SIGINT))
    check(b"3", 44100)
    check(b"4", 48000)
    check(b":", 88200)
    check(b"9", 96000)
    check(b";", 176400)
    check(b"<", 192000)
    for mode in (b"0", b"2", b"3"):
        check(b"3", 44100, mode)
    check(b"3", 44100, volume=False)
    check(b"3", 44100, volume="mute")
    refused()
    check(b"3", 44100, codec=b"f")
    check(b"3", 44100, threshold=20)
    check(b"3", 44100, codec=b"x", expect_event=0x80090000 | ord("x"))
    check(b"3", 44100, mode=b"0", expect_event=0x80110000 | ord("p"))
