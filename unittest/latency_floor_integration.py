#!/usr/bin/env python3
"""分发协程去掉事件循环 1 ms 节拍之后的端到端延迟。"""
import argparse
import os
import time

from protocol_baseline_integration import (
    Broker, Client, connect, connect_packet, flow_properties, publish_meta, publish_qos, puback,
    subscribe)


TOPIC = 'pr8/lat'
PAYLOAD = b'x' * 64
SAMPLES = 1000


def percentiles(samples):
    ordered = sorted(samples)
    count = len(ordered)
    return ordered[count // 2], ordered[int(count * 0.9)], ordered[int(count * 0.99)]


def exchange(pub, sub, qos):
    samples = []
    for index in range(SAMPLES):
        started = time.perf_counter()
        publish_qos(pub, TOPIC, PAYLOAD, 5, qos, (index % 65535) + 1)
        header, body = sub.read(2)
        samples.append((time.perf_counter() - started) * 1000)
        topic, packet_id, payload = publish_meta(header, body, 5)
        if topic != TOPIC or payload != PAYLOAD:
            raise AssertionError('delivery %s %r' % (topic, payload[:16]))
        if qos:
            puback(sub, packet_id)
            ack_header, ack_body = pub.read(2)
            if ack_header != 0x40 or int.from_bytes(ack_body[:2], 'big') != (index % 65535) + 1:
                raise AssertionError('PUBACK %s %s' % (ack_header, ack_body.hex()))
        time.sleep(0.001)
    return samples


def connect_publisher(broker, threads, sub_id):
    pub_id = 'pr8-lat-pub'
    pub = Client(broker.port)
    connect(pub, pub_id, 5, 60)
    sub_thread = broker.thread_of(sub_id)
    pub_thread = broker.thread_of(pub_id)
    if threads > 1 and sub_thread == pub_thread:
        pub.close()
        pub_id = 'pr8-lat-pub2'
        pub = Client(broker.port)
        connect(pub, pub_id, 5, 60)
        pub_thread = broker.thread_of(pub_id)
    print('threads=%d sub=%s pub=%s sub_thread=%s pub_thread=%s' % (
        threads, sub_id, pub_id, sub_thread, pub_thread), flush=True)
    return pub


def qos0_round_trip(binary, threads):
    broker = Broker(binary, threads, 30, 10)
    sub = None
    pub = None
    try:
        sub_id = 'pr8-lat-sub'
        sub = Client(broker.port)
        connect(sub, sub_id, 5, 60)
        subscribe(sub, TOPIC, 5, qos=0)
        pub = connect_publisher(broker, threads, sub_id)
        samples = exchange(pub, sub, 0)
        p50, p90, p99 = percentiles(samples)
        print('qos0 threads=%d n=%d p50=%.3fms p90=%.3fms p99=%.3fms min=%.3fms' % (
            threads, len(samples), p50, p90, p99, min(samples)), flush=True)
        if not p50 < 0.5 or not p99 < 2:
            raise AssertionError('qos0 threads=%d p50=%.3f p99=%.3f' % (threads, p50, p99))
    finally:
        if pub:
            pub.close()
        if sub:
            sub.close()
        broker.close()


def qos1_round_trip(binary):
    broker = Broker(binary, 2, 30, 10)
    sub = None
    pub = None
    try:
        sub = Client(broker.port)
        connect(sub, 'pr8-q1-sub', 5, 60)
        subscribe(sub, TOPIC, 5, qos=1)
        pub = Client(broker.port)
        connect(pub, 'pr8-q1-pub', 5, 60)
        print('qos1 sub_thread=%s pub_thread=%s' % (
            broker.thread_of('pr8-q1-sub'), broker.thread_of('pr8-q1-pub')), flush=True)
        samples = exchange(pub, sub, 1)
        p50, p90, p99 = percentiles(samples)
        print('qos1 threads=2 n=%d p50=%.3fms p90=%.3fms p99=%.3fms min=%.3fms' % (
            len(samples), p50, p90, p99, min(samples)), flush=True)
        if not p50 < 0.8:
            raise AssertionError('qos1 p50=%.3f' % p50)
    finally:
        if pub:
            pub.close()
        if sub:
            sub.close()
        broker.close()


def proc_cpu_seconds(pid):
    raw = open('/proc/%d/stat' % pid).read()
    fields = raw[raw.rfind(')') + 2:].split()
    ticks = os.sysconf('SC_CLK_TCK')
    return (int(fields[11]) + int(fields[12])) / float(ticks)


def idle_cpu(binary):
    broker = Broker(binary, 1, 30, 10)
    try:
        time.sleep(0.5)
        before = proc_cpu_seconds(broker.proc.pid)
        time.sleep(5)
        after = proc_cpu_seconds(broker.proc.pid)
        percent = (after - before) / 5.0 * 100.0
        print('idle_cpu %.3f%%' % percent, flush=True)
        if not percent < 3.0:
            raise AssertionError('idle cpu %.3f%%' % percent)
    finally:
        broker.close()


def worker_full_inbox_does_not_spin(binary):
    # 1 个 v5 QoS1 订阅者 Receive Maximum=1 且不回 PUBACK。1500 条把单个 worker 的
    # 1000 槽填满，其余留在收件箱。静置 3 秒时不能因为兜底唤醒空转到单核 100%。
    broker = Broker(binary, 1, 60, 10)
    sub = None
    pub = None
    try:
        sub = Client(broker.port)
        connect(sub, 'pr8-full-sub', 5, 60, flow_properties(receive_maximum=1))
        subscribe(sub, TOPIC, 5, qos=1)
        pub = Client(broker.port)
        connect(pub, 'pr8-full-pub', 5, 60)
        for index in range(1500):
            packet_id = index + 1
            publish_qos(pub, TOPIC, PAYLOAD, 5, 1, packet_id)
            header, body = pub.read(2)
            if header != 0x40 or int.from_bytes(body[:2], 'big') != packet_id:
                raise AssertionError('PUBACK %s %s' % (header, body.hex()))
        time.sleep(0.3)
        before = proc_cpu_seconds(broker.proc.pid)
        time.sleep(3)
        percent = (proc_cpu_seconds(broker.proc.pid) - before) / 3.0 * 100.0
        print('worker_full_cpu %.3f%%' % percent, flush=True)
        if not percent < 50.0:
            raise AssertionError('worker full cpu %.3f%%' % percent)
    finally:
        if pub:
            pub.close()
        if sub:
            sub.close()
        broker.close()


def cross_thread_takeover_latency(binary):
    broker = Broker(binary, 2, 30, 10)
    done = 0
    attempts = 0
    try:
        while done < 20 and attempts < 80:
            attempts += 1
            client_id = 'pr8-take-%02d' % attempts
            old = Client(broker.port)
            new = None
            try:
                connect(old, client_id, 5, 30)
                old_thread = broker.thread_of(client_id)
                new = Client(broker.port)
                started = time.perf_counter()
                new.send(connect_packet(client_id, 5, 30))
                header, body = new.read(2)
                elapsed_ms = (time.perf_counter() - started) * 1000
                if header != 0x20 or len(body) < 2 or body[1] != 0:
                    raise AssertionError('CONNACK 0x%02x %s' % (header, body.hex()))
                new_thread = broker.thread_of(client_id)
                if old_thread == new_thread:
                    continue
                print('takeover %d %.3fms %s -> %s' % (
                    done + 1, elapsed_ms, old_thread, new_thread), flush=True)
                if not elapsed_ms < 50:
                    raise AssertionError('CONNACK %.3fms' % elapsed_ms)
                done += 1
            finally:
                old.close()
                if new:
                    new.close()
        if done < 20:
            raise AssertionError('cross-thread takeovers %d in %d attempts\n%s' % (
                done, attempts, broker.tail()))
    finally:
        broker.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--broker', required=True)
    args = parser.parse_args()
    qos0_round_trip(args.broker, 1)
    qos0_round_trip(args.broker, 2)
    qos1_round_trip(args.broker)
    idle_cpu(args.broker)
    worker_full_inbox_does_not_spin(args.broker)
    cross_thread_takeover_latency(args.broker)
    print('PASS latency floor', flush=True)


if __name__ == '__main__':
    main()
