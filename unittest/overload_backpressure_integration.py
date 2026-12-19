#!/usr/bin/env python3
"""过载背压、会话配额和跨客户端队头阻塞。"""
from __future__ import print_function

import argparse
import os
import re
import socket
import struct
import subprocess
import threading
import time

from protocol_baseline_integration import (
    Broker, Client, connect, packet, puback, publish_meta, subscribe, utf)


def qos0_packet(topic, payload, version):
    props = b'\x00' if version >= 5 else b''
    return packet(0x30, utf(topic) + props + payload)


def percentile(values, fraction):
    ordered = sorted(values)
    if not ordered:
        raise AssertionError('empty latency sample')
    index = int(round((len(ordered) - 1) * fraction))
    return ordered[index]


def parse_flood(text):
    match = re.search(
        r'flood sent=(\d+) acked=(\d+) acked_ok=(\d+) acked_quota=(\d+) rc=(\d+)', text)
    if match is None:
        raise AssertionError('flood output: %s' % text)
    return tuple(int(match.group(i)) for i in range(1, 6))


def qos1_success_means_delivered(binary, flood):
    broker = Broker(binary, 2, 60, 10, monitor=True, log_level='error')
    seen = set()
    errors = []
    stop = threading.Event()
    try:
        subscriber = Client(broker.port)
        connect(subscriber, 'pr10-sub', 5, 60)
        subscribe(subscriber, 'pr10/t', 5, qos=1)

        def collect():
            while not stop.is_set():
                try:
                    header, body = subscriber.read(0.2)
                except TimeoutError:
                    continue
                except (EOFError, ConnectionError, OSError) as exc:
                    if not stop.is_set():
                        errors.append(exc)
                    return
                if header >> 4 != 3:
                    continue
                _topic, packet_id, payload = publish_meta(header, body, 5)
                if len(payload) >= 12:
                    who = int.from_bytes(payload[:4], 'big')
                    seq = int.from_bytes(payload[4:12], 'big')
                    seen.add((who, seq))
                if packet_id:
                    puback(subscriber, packet_id)

        thread = threading.Thread(target=collect)
        thread.start()
        proc = subprocess.run(
            [flood, '127.0.0.1', str(broker.port), 'pr10/t', '4', '5', '4096', '128', '5',
             'pr10-pub-'],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=30)
        # 发布结束后继续排空，直到 2 秒没有新报文，最多再等 20 秒。
        last_count = -1
        idle_since = time.monotonic()
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            current = len(seen)
            if current != last_count:
                last_count = current
                idle_since = time.monotonic()
            elif time.monotonic() - idle_since >= 2:
                break
            time.sleep(0.05)
        stop.set()
        thread.join(timeout=5)
        if errors:
            raise AssertionError('subscriber dropped: %s\n%s' % (errors[0], broker.tail()))
        if proc.returncode != 0:
            raise AssertionError('flood rc=%s stdout=%s stderr=%s\n%s' % (
                proc.returncode, proc.stdout, proc.stderr, broker.tail()))
        sent, acked, acked_ok, acked_quota, _rc = parse_flood(proc.stdout)
        print('qos1 sent=%d acked=%d acked_ok=%d acked_quota=%d distinct=%d' % (
            sent, acked, acked_ok, acked_quota, len(seen)), flush=True)
        if sent <= 0 or acked <= 0:
            raise AssertionError('flood produced no traffic: %s' % proc.stdout)
        if acked_ok + acked_quota != acked:
            raise AssertionError('acked_ok %d + acked_quota %d != acked %d' % (
                acked_ok, acked_quota, acked))
        if len(seen) < acked_ok:
            raise AssertionError('delivered distinct %d < acked_ok %d\n%s' % (
                len(seen), acked_ok, broker.tail()))
    finally:
        stop.set()
        broker.close()


def send_qos0(client, topic, payload, count, version):
    blob = qos0_packet(topic, payload, version) * count
    client.sock.settimeout(60)
    started = time.monotonic()
    client.sock.sendall(blob)
    return time.monotonic() - started


def drain_qos0(client, version, expected, timeout):
    got = 0
    deadline = time.monotonic() + timeout
    while got < expected and time.monotonic() < deadline:
        try:
            header, _body = client.read(min(0.2, deadline - time.monotonic()))
        except TimeoutError:
            continue
        if header >> 4 == 3:
            got += 1
    return got


def recv_fast(flood, port, topic, client_id, count):
    reader = subprocess.Popen(
        [flood, 'recv', '127.0.0.1', str(port), topic, client_id, str(count)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    ready = reader.stdout.readline()
    if not ready.startswith('recv ready'):
        reader.kill()
        reader.communicate()
        raise AssertionError('fast receiver did not subscribe: %r' % ready)
    return reader


def finish_fast(reader, count, label, broker):
    try:
        out, err = reader.communicate(timeout=90)
    except subprocess.TimeoutExpired:
        reader.kill()
        out, err = reader.communicate()
        raise AssertionError('%s receiver timed out: %s %s\n%s' % (
            label, out, err, broker.tail()))
    match = re.search(r'recv count=(\d+)', out)
    received = int(match.group(1)) if match else 0
    if reader.returncode != 0 or received != count:
        raise AssertionError('%s got %d / %d stderr %s\n%s' % (
            label, received, count, err, broker.tail()))
    return received


def slow_consumer_isolated(binary, flood):
    topic = 'pr10/fan'
    # 1 字节能全部躺进 SO_SNDBUF，发送耗时是 0。载荷总量必须大于发送缓冲。
    # 快订阅者用缓冲读，避免逐包解析在 CI 上落后，把连接拖进 5s 发送超时。
    count = 100000
    payload = b'x' * 128
    fast_only = Broker(binary, 2, 60, 10, monitor=True, log_level='error')
    reader = None
    try:
        reader = recv_fast(flood, fast_only.port, topic, 'pr10-fast-only', count)
        publisher = Client(fast_only.port)
        connect(publisher, 'pr10-q0-base', 5, 60)
        snd = publisher.sock.getsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF)
        if count * len(payload) <= snd:
            raise AssertionError('payload %d does not exceed SO_SNDBUF %d' % (
                count * len(payload), snd))
        baseline = send_qos0(publisher, topic, payload, count, 5)
        received = finish_fast(reader, count, 'fast-only', fast_only)
        reader = None
        if received != count:
            raise AssertionError('fast-only received %d / %d in %.3fs\n%s' % (
                received, count, baseline, fast_only.tail()))
    finally:
        if reader is not None:
            reader.kill()
            reader.communicate()
        fast_only.close()

    broker = Broker(binary, 2, 60, 10, monitor=True, log_level='error')
    reader = None
    try:
        slow = Client(broker.port, rcvbuf=4096)
        connect(slow, 'pr10-slow', 5, 60)
        subscribe(slow, topic, 5, qos=0)
        reader = recv_fast(flood, broker.port, topic, 'pr10-fast', count)
        publisher = Client(broker.port)
        connect(publisher, 'pr10-q0-pub', 5, 60)
        elapsed = send_qos0(publisher, topic, payload, count, 5)
        received = finish_fast(reader, count, 'fast consumer', broker)
        reader = None
        rejects = broker.wait_counter('publish_target_rejects', 1, timeout=8)
        print('slow isolated baseline=%.3fs mixed=%.3fs fast=%d rejects=%s' % (
            baseline, elapsed, received, rejects), flush=True)
        if elapsed >= baseline * 1.5:
            raise AssertionError('publisher took %.3fs, fast-only %.3fs\n%s' % (
                elapsed, baseline, broker.tail()))
    finally:
        if reader is not None:
            reader.kill()
            reader.communicate()
        broker.close()


def backpressure_engages_without_loss(binary, flood):
    # 默认 session_cap=2000。1 字节配 cap=8 会把背压测成另一条路径。
    broker = Broker(binary, 2, 60, 10, monitor=True, log_level='error')
    sent_count = 200000
    payload = b'z' * 128
    reader = None
    try:
        reader = subprocess.Popen(
            [flood, 'recv', '127.0.0.1', str(broker.port), 'pr10/bp', 'pr10-bp-sub',
             str(sent_count)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        ready = reader.stdout.readline()
        if not ready.startswith('recv ready'):
            err = reader.stderr.read() if reader.stderr else ''
            raise AssertionError('receiver did not subscribe: %r %s\n%s' % (
                ready, err, broker.tail()))
        publisher = Client(broker.port)
        connect(publisher, 'pr10-bp-pub', 5, 60)
        send_qos0(publisher, 'pr10/bp', payload, sent_count, 5)
        try:
            out, err = reader.communicate(timeout=120)
        except subprocess.TimeoutExpired:
            reader.kill()
            out, err = reader.communicate()
            raise AssertionError('receiver timed out: %s %s\n%s' % (out, err, broker.tail()))
        received = 0
        match = re.search(r'recv count=(\d+)', out)
        if match:
            received = int(match.group(1))
        waits = broker.wait_counter('publish_backpressure_waits', 1, timeout=8)
        print('backpressure sent=%d received=%d waits=%s' % (
            sent_count, received, waits), flush=True)
        if reader.returncode != 0 or received != sent_count or waits < 1:
            raise AssertionError('received %d sent %d waits %s stderr %s\n%s' % (
                received, sent_count, waits, err, broker.tail()))
    finally:
        if reader is not None and reader.poll() is None:
            reader.kill()
            reader.wait(timeout=3)
        broker.close()


def stall_clears_after_drain(binary, flood):
    # 一次 EAGAIN 之后排空并静置，同一条会话后续突发仍要背压，不能把 20 万条丢掉。
    broker = Broker(binary, 2, 60, 10, monitor=True, log_level='error')
    warmup = 1500
    burst = 200000
    payload = b'p' * 128
    reader = None
    try:
        reader = subprocess.Popen(
            [flood, 'stall-recover', '127.0.0.1', str(broker.port), 'pr10/stall',
             'pr10-stall-sub', str(warmup), str(burst)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        ready = reader.stdout.readline()
        if not ready.startswith('recv ready'):
            err = reader.stderr.read() if reader.stderr else ''
            raise AssertionError('receiver did not subscribe: %r %s\n%s' % (
                ready, err, broker.tail()))
        publisher = Client(broker.port)
        connect(publisher, 'pr10-stall-pub', 5, 60)
        send_qos0(publisher, 'pr10/stall', payload, warmup, 5)
        drained_line = reader.stdout.readline()
        if not drained_line.startswith('drained %d' % warmup):
            raise AssertionError('warmup drain %r\n%s' % (drained_line, broker.tail()))
        broker.wait_exact({'queued_messages': 0}, timeout=8)
        burst_ready = reader.stdout.readline()
        if not burst_ready.startswith('burst ready'):
            raise AssertionError('burst not started: %r\n%s' % (burst_ready, broker.tail()))
        before = broker.counter('publish_backpressure_waits') or 0
        send_qos0(publisher, 'pr10/stall', payload, burst, 5)
        try:
            out, err = reader.communicate(timeout=120)
        except subprocess.TimeoutExpired:
            reader.kill()
            out, err = reader.communicate()
            raise AssertionError('stall receiver timed out: %s %s\n%s' % (out, err, broker.tail()))
        received = 0
        match = re.search(r'recv count=(\d+)', out)
        if match:
            received = int(match.group(1))
        waits = broker.wait_counter('publish_backpressure_waits', before + 1, timeout=8)
        print('stall recover warmup=%d burst=%d received=%d waits=%s before=%s' % (
            warmup, burst, received, waits, before), flush=True)
        if reader.returncode != 0 or received != burst or waits <= before:
            raise AssertionError('received %d burst %d waits %s before %s stderr %s\n%s' % (
                received, burst, waits, before, err, broker.tail()))
    finally:
        if reader is not None and reader.poll() is None:
            reader.kill()
            reader.wait(timeout=3)
        broker.close()


def no_hol_across_clients(binary, flood):
    broker = Broker(binary, 1, 60, 10, monitor=True, log_level='error')
    reader = None
    count = 5000
    try:
        slow = Client(broker.port, rcvbuf=4096)
        connect(slow, 'pr10-hol-slow', 5, 60)
        subscribe(slow, 'pr10/slow', 5, qos=0)
        reader = subprocess.Popen(
            [flood, 'recv', '127.0.0.1', str(broker.port), 'pr10/fast', 'pr10-hol-fast',
             str(count), 'lat'],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        ready = reader.stdout.readline()
        if not ready.startswith('recv ready'):
            raise AssertionError('fast receiver did not subscribe: %r\n%s' % (ready, broker.tail()))
        slow_publisher = Client(broker.port)
        connect(slow_publisher, 'pr10-hol-slow-pub', 5, 60)
        fast_publisher = Client(broker.port)
        connect(fast_publisher, 'pr10-hol-pub', 5, 60)
        slow_publisher.sock.settimeout(30)
        fast_publisher.sock.settimeout(30)
        slow_packet = qos0_packet('pr10/slow', b's', 5)
        # 慢订阅者单独一条连接。它的等待发生在自己的读协程里，不能算进 C2 的延迟。
        slow_publisher.sock.sendall(slow_packet * 2000)
        time.sleep(0.2)
        for seq in range(count):
            slow_publisher.sock.sendall(slow_packet)
            stamp = time.monotonic_ns()
            fast_publisher.sock.sendall(qos0_packet(
                'pr10/fast', stamp.to_bytes(8, 'big') + struct.pack('!I', seq), 5))
        try:
            out, err = reader.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            reader.kill()
            out, err = reader.communicate()
            raise AssertionError('fast receiver timed out: %s %s\n%s' % (out, err, broker.tail()))
        match = re.search(r'recv count=(\d+).*p99_ns=(\d+)', out)
        if match is None:
            raise AssertionError('latency output %r %r\n%s' % (out, err, broker.tail()))
        received = int(match.group(1))
        p99 = int(match.group(2))
        print('no-hol %s' % match.group(0), flush=True)
        if received != count:
            raise AssertionError('fast received %d, want %d\n%s' % (received, count, broker.tail()))
        if p99 >= 20 * 1000 * 1000:
            raise AssertionError('C2 p99 %d ns\n%s' % (p99, broker.tail()))
    finally:
        if reader is not None and reader.poll() is None:
            reader.kill()
            reader.wait(timeout=3)
        broker.close()


def counters_drain_to_zero(binary):
    broker = Broker(binary, 1, 60, 10, monitor=True, log_level='error')
    try:
        subscriber = Client(broker.port)
        connect(subscriber, 'pr10-drain-sub', 5, 60)
        subscribe(subscriber, 'pr10/drain', 5, qos=0)
        publisher = Client(broker.port)
        connect(publisher, 'pr10-drain-pub', 5, 60)
        send_qos0(publisher, 'pr10/drain', b'd', 20, 5)
        drain_qos0(subscriber, 5, 20, 3)
        subscriber.sock.close()
        publisher.sock.close()
        time.sleep(2)
        protocol = broker.wait_exact({'queued_messages': 0}, timeout=5)
        print('queued_messages=%s' % protocol.get('queued_messages'), flush=True)
    finally:
        broker.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--broker', required=True)
    parser.add_argument('--flood', required=True)
    args = parser.parse_args()
    if not os.path.isfile(args.flood):
        raise SystemExit('flooder binary not found')
    qos1_success_means_delivered(args.broker, args.flood)
    slow_consumer_isolated(args.broker, args.flood)
    backpressure_engages_without_loss(args.broker, args.flood)
    stall_clears_after_drain(args.broker, args.flood)
    no_hol_across_clients(args.broker, args.flood)
    counters_drain_to_zero(args.broker)
    print('overload backpressure integration passed', flush=True)


if __name__ == '__main__':
    main()
