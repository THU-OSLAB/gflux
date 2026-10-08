#!/usr/bin/env python3
"""Matched-resource TCP echo RTT probe; not an AE throughput/SLO benchmark."""
import argparse
import json
import socket
import time

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('address')
p.add_argument('--port',type=int,default=18080)
p.add_argument('--samples',type=int,default=3000)
p.add_argument('--size',type=int,default=64)
a=p.parse_args()
payload=bytes((i % 251 for i in range(a.size)))
latencies=[]
with socket.create_connection((a.address,a.port),timeout=20) as s:
    s.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
    s.settimeout(20)
    for i in range(a.samples+200):
        start=time.perf_counter_ns()
        s.sendall(payload)
        reply=bytearray()
        while len(reply)<len(payload):
            part=s.recv(len(payload)-len(reply))
            if not part: raise RuntimeError('premature EOF')
            reply.extend(part)
        duration=time.perf_counter_ns()-start
        if reply!=payload: raise RuntimeError('payload mismatch')
        if i>=200: latencies.append(duration/1000)
    s.shutdown(socket.SHUT_WR)
    if s.recv(1): raise RuntimeError('unexpected trailing data')
latencies.sort()
def percentile(q): return latencies[min(len(latencies)-1,int(q*len(latencies)))]
print(json.dumps({'address':a.address,'samples':len(latencies),'bytes':a.size,
                  'rtt_us':{'p50':percentile(.5),'p95':percentile(.95),'p99':percentile(.99)},
                  'raw_us':latencies},indent=2))
