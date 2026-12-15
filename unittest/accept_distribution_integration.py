#!/usr/bin/env python3
"""PR-9：单 acceptor 按序号把连接轮转交给各事件线程。"""
import argparse
import os
import re
import subprocess
import time

from protocol_baseline_integration import Broker, Client, connect, connect_packet


def wait_workers(broker):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        text = (broker.root / 'broker.log').read_text(errors='replace')
        if 'All threads registered' in text:
            return
        time.sleep(0.02)
    raise AssertionError('workers not ready\n' + broker.tail())


def cpu_jiffies(pid):
    raw = open('/proc/%d/stat' % pid).read()
    rest = raw.rsplit(')', 1)[1].split()
    return int(rest[11]) + int(rest[12])


def round_robin_threads_4(binary):
    broker = Broker(binary, 4, 30, 10)
    clients = []
    try:
        wait_workers(broker)
        threads = []
        for i in range(40):
            client = Client(broker.port)
            clients.append(client)
            connect(client, 'pr9-rr-%d' % i, 5, 60)
            threads.append(broker.thread_of('pr9-rr-%d' % i))
        counts = {}
        for thread in threads:
            counts[thread] = counts.get(thread, 0) + 1
        if len(counts) != 4 or any(count != 10 for count in counts.values()):
            raise AssertionError('distribution %s list %s' % (counts, threads))
        for i in range(1, len(threads)):
            if threads[i] == threads[i - 1]:
                raise AssertionError('adjacent clients share thread %s: %s' % (threads[i], threads))
    finally:
        for client in clients:
            client.close()
        broker.close()


def max_connections_no_spin(binary):
    broker = Broker(binary, 2, 30, 10, max_connections=5)
    held = []
    sixth = None
    try:
        wait_workers(broker)
        # 就绪探测自己也会占一个连接，等它退出后再把名额占满。
        time.sleep(0.5)
        for i in range(5):
            client = Client(broker.port)
            held.append(client)
            connect(client, 'pr9-max-%d' % i, 5, 60)
        sixth = Client(broker.port)
        sixth.send(connect_packet('pr9-max-5', 5, 60))
        hz = os.sysconf('SC_CLK_TCK')
        started = time.monotonic()
        before = cpu_jiffies(broker.proc.pid)
        got_connack = False
        try:
            sixth.read(1)
            got_connack = True
        except TimeoutError:
            got_connack = False
        elapsed = time.monotonic() - started
        used = (cpu_jiffies(broker.proc.pid) - before) / float(hz)
        if broker.proc.poll() is not None:
            raise AssertionError('broker exited\n' + broker.tail())
        if got_connack:
            raise AssertionError('sixth client got CONNACK while at max_connections')
        if elapsed <= 0 or used / elapsed >= 0.20:
            raise AssertionError('broker CPU %.1f%% over %.3fs while at cap' % (
                100.0 * used / elapsed if elapsed else 0, elapsed))
        held[0].close()
        header, body = sixth.read(2)
        if header != 0x20 or body[1] != 0:
            raise AssertionError('CONNACK %s %s' % (header, body.hex()))
    finally:
        if sixth is not None:
            sixth.close()
        for client in held:
            client.close()
        broker.close()


def connect_storm(binary, storm):
    broker = Broker(binary, 2, 30, 10, max_connections=10000, backlog=4096, log_level='error')
    try:
        proc = subprocess.run(
            [storm, str(broker.port), '8', '500'],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=60)
        print(proc.stdout, flush=True)
        if proc.returncode != 0:
            raise AssertionError('storm rc=%s\n%s\n%s\n%s' % (
                proc.returncode, proc.stdout, proc.stderr, broker.tail()))
        match = re.search(r'failed=(\d+)\s+elapsed=[\d.]+ms\s+rate=([\d.]+)/s', proc.stdout)
        if match is None:
            raise AssertionError('unparsed storm output: %s' % proc.stdout)
        failed = int(match.group(1))
        rate = float(match.group(2))
        if failed != 0:
            raise AssertionError('failed=%s' % failed)
        if rate < 10000:
            raise AssertionError('rate %s < 10000/s' % rate)
    finally:
        broker.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--broker', required=True)
    parser.add_argument('--storm', required=True)
    args = parser.parse_args()
    round_robin_threads_4(args.broker)
    max_connections_no_spin(args.broker)
    connect_storm(args.broker, args.storm)
    print('PASS accept distribution', flush=True)


if __name__ == '__main__':
    main()
