#!/usr/bin/env python3
"""Small XVC 1.0 client used to smoke-test the RK3588 xvcserver."""
import socket
import struct
import sys
import time

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.1.100"
PORT = 2542


def recv_exact(s, n):
    buf = b""
    while len(buf) < n:
        chunk = s.recv(n - len(buf))
        if not chunk:
            raise RuntimeError("connection closed")
        buf += chunk
    return buf


def shift(s, tms_bits, tdi_bits=None):
    """Send one XVC shift command; return list of sampled TDO bits (LSB first)."""
    if tdi_bits is None:
        tdi_bits = [0] * len(tms_bits)
    assert len(tms_bits) == len(tdi_bits)
    n = len(tms_bits)
    nb = (n + 7) // 8
    tms = bytearray(nb)
    tdi = bytearray(nb)
    for i, (t, d) in enumerate(zip(tms_bits, tdi_bits)):
        tms[i // 8] |= (t & 1) << (i % 8)
        tdi[i // 8] |= (d & 1) << (i % 8)
    s.sendall(b"shift:" + struct.pack("<I", n) + bytes(tms) + bytes(tdi))
    tdo = recv_exact(s, nb)
    return [(tdo[i // 8] >> (i % 8)) & 1 for i in range(n)]


def bits_to_int(bits):
    return sum(b << i for i, b in enumerate(bits))


def main():
    with socket.create_connection((HOST, PORT), timeout=10) as s:
        s.sendall(b"getinfo:")
        info = b""
        while not info.endswith(b"\n"):
            info += s.recv(1)
        print("getinfo ->", info.rstrip(b"\n").decode())

        s.sendall(b"settck:" + struct.pack("<I", 100))
        actual = struct.unpack("<I", recv_exact(s, 4))[0]
        print("settck(100ns) -> actual %d ns" % actual)

        t0 = time.monotonic()
        tdo = shift(s, [0] * 1024, [(i >> 3) & 1 for i in range(1024)])
        elapsed = time.monotonic() - t0
        print("shift(1024 bits) -> %d TDO ones, %.3f s (~%.1f kHz TCK)" %
              (sum(tdo), elapsed, 1024 / elapsed / 1000))

        # JTAG IDCODE scan: reset -> idle -> select DR -> shift 32 bits -> idle
        seq = [1] * 5 + [0]                       # Test-Logic-Reset, idle
        seq += [1, 0, 0]                          # Select-DR, Capture-DR, Shift-DR
        seq += [0] * 31 + [1]                     # 32 DR bits, exit via TMS=1
        seq += [1, 0]                             # Update-DR, idle
        tdo = shift(s, seq, [0] * len(seq))
        idcode_bits = tdo[9:41]
        idcode = bits_to_int(idcode_bits)
        print("IDCODE scan -> 0x%08X (%s)" %
              (idcode, "plausible" if idcode not in (0, 0xFFFFFFFF) else "no chain / floating"))
        print("raw TDO bits:", "".join(str(b) for b in tdo))

        # Retry with a much longer reset (some chains need >5 TCK cycles).
        seq2 = [1] * 50 + [0, 1, 0, 0] + [0] * 31 + [1] + [1, 0]
        tdo2 = shift(s, seq2, [0] * len(seq2))
        idcode2 = bits_to_int(tdo2[54:86])
        print("IDCODE after 50 reset clocks -> 0x%08X" % idcode2)


if __name__ == "__main__":
    main()
