"""Local SlimProto stream with a paced PCM consumer and deterministic stalls."""
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

from test_pcm import command, listener, send, wait_for


def exercise(gap, mode="32", buffers="1024:3072", lead=1):
    # Vary the samples to catch dropped, repeated or reordered blocks.
    hz = 48000
    samples = [(i % 2048) - 1024 for i in range(hz * (lead + 2))]
    raw = b"".join(struct.pack("<hh", i, -i) for i in samples)
    expected = b"".join(struct.pack("<ii", i << 16, -i << 16) for i in samples)
    with listener() as slim, listener() as http:
        args = command()
        if "--v3" in sys.argv:
            args[-1] = sys.argv[sys.argv.index("--v3") + 1]
        proc = subprocess.Popen([*args, "-s", "127.0.0.1:%d" % slim.getsockname()[1],
                                 "-b", "512:2048" if "--v3" in sys.argv else buffers,
                                 "-o", "-", "-a", mode, "-r", "44100,48000", "-c", "pcm,flac",
                                 "-m", "02:00:00:00:00:01"], stdout=subprocess.PIPE)
        signal.alarm(18)
        try:
            with slim.accept()[0] as conn:
                conn.settimeout(3)
                wait_for(conn, b"HELO")
                send(conn, b"aude\x01\x01")
                send(conn, b"strms1p1421\x01\x00\x000" + bytes(7) + struct.pack(">H", http.getsockname()[1])
                     + socket.inet_aton("127.0.0.1") + b"GET / HTTP/1.0\r\n\r\n")
                with http.accept()[0] as stream:
                    stream.recv(1024)
                    stream.sendall(b"HTTP/1.0 200 OK\r\nContent-Length: %d\r\n\r\n" % len(raw))
                    # Send 200 ms at a time. The next chunk is late.
                    def feed():
                        chunk = hz * 4 // 5
                        for i in range(lead * 5):
                            stream.sendall(raw[i * chunk:(i + 1) * chunk])
                            time.sleep(0.2)
                        time.sleep(gap)
                        stream.sendall(raw[lead * 5 * chunk:])
                        stream.shutdown(socket.SHUT_WR)

                    start = time.monotonic()
                    sender = threading.Thread(target=feed, daemon=True)
                    sender.start()
                    pcm = bytearray()
                    empty = refill = False
                    stalls = gaps = longest = 0
                    while len(pcm) < len(expected):
                        rate, block = struct.unpack("<II", proc.stdout.read(8))
                        frames = block & 0xffff
                        if not frames and rate >> 16 in (0x8018, 0x8019):
                            gaps += (rate >> 16) == 0x8018
                            longest = max(longest, rate & 0xffff)
                            continue
                        if frames:
                            if not pcm:
                                first = time.monotonic() - start
                            assert rate == hz
                            pcm.extend(proc.stdout.read(8 * frames))
                            empty = False
                            time.sleep(frames / hz)
                        elif pcm:
                            if not empty:
                                stalls += 1
                            empty = True
                            refill |= (rate >> 16) == 0x8017
                    sender.join()
                    assert pcm == expected
                    print(f"{mode} gap={gap}s gaps={gaps} longest={longest}ms first={first:.3f}s empty episodes={stalls} refill={refill} samples OK")
                    if "--v3" not in sys.argv:
                        if lead > 1:
                            assert first < lead and gaps == 1 and longest >= 1000
                        if mode != "32" or gap < 0.7:
                            assert stalls == 0
                        else:
                            assert stalls == 1 and refill and gaps == 1 and longest >= 1000
        finally:
            signal.alarm(0)
            proc.kill()
            proc.wait()


if __name__ == "__main__":
    signal.signal(signal.SIGALRM, lambda *_: signal.raise_signal(signal.SIGINT))
    exercise(0.5)
    exercise(1.6)
    if "--v3" not in sys.argv:
        exercise(1.6, "32:high", "1024:5120")
        exercise(1.6, "32:max", "1024:8192")
        exercise(1.6, lead=5)
        exercise(1.6, "32:high", "1024:5120", lead=5)
        exercise(1.6, "32:max", "1024:8192", lead=5)
