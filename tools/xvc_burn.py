#!/usr/bin/env python3
"""Hold the XVC server busy so GPIO levels can be sampled from another session."""
import socket
import struct
import time

HOST = "192.168.1.100"  # change to your board IP

with socket.create_connection((HOST, 2542), timeout=5) as s:
    payload = b"shift:" + struct.pack("<I", 2048) + bytes(256) + bytes(256)
    end = time.monotonic() + 10
    while time.monotonic() < end:
        s.sendall(payload)
        s.recv(256)
