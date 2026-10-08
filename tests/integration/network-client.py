#!/usr/bin/env python3
"""Verify byte-exact FastNet TCP echo from a separate physical client."""
import argparse
import concurrent.futures
import json
import socket
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address")
    parser.add_argument("--port", type=int, default=18080)
    parser.add_argument("--connections", type=int, default=8)
    parser.add_argument("--rounds", type=int, default=10)
    args = parser.parse_args()
    if not 1 <= args.connections <= 128 or not 1 <= args.rounds <= 10000:
        parser.error("connections must be 1..128 and rounds 1..10000")
    sizes = [1, 64, 1500, 4096, 65536]

    def verify(index):
        sent = 0
        with socket.create_connection((args.address, args.port), timeout=20) as stream:
            stream.settimeout(20)
            for iteration in range(args.rounds):
                for size in sizes:
                    payload = bytes((i + index * 17 + iteration) % 251 for i in range(size))
                    stream.sendall(payload)
                    received = bytearray()
                    while len(received) < size:
                        data = stream.recv(size - len(received))
                        if not data:
                            raise RuntimeError(f"connection {index}: premature EOF")
                        received.extend(data)
                    if received != payload:
                        raise RuntimeError(f"connection {index}: payload mismatch at size {size}")
                    sent += size
            stream.shutdown(socket.SHUT_WR)
            if stream.recv(1):
                raise RuntimeError("unexpected bytes after final echo")
        return sent

    start = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.connections) as pool:
        total = sum(pool.map(verify, range(args.connections)))
    print(json.dumps({"address": args.address, "port": args.port,
                      "connections": args.connections,
                      "requests": args.connections * args.rounds * len(sizes),
                      "bytes_verified": total, "seconds": time.monotonic() - start,
                      "result": "pass"}, indent=2))


if __name__ == "__main__":
    main()
