#!/usr/bin/env python3
"""QoS1/2 全部在线目标被线程队列拒绝时的确认语义。"""
import argparse
import struct

from protocol_baseline_integration import (
    Broker, Client, connect, expect_puback, packet, publish, publish_qos, subscribe)

FLOOD = 20000


def mqtt_publish(topic, payload, version, qos=0, packet_id=0):
    body = utf8(topic)
    if qos:
        body += struct.pack('!H', packet_id)
    if version >= 5:
        body += b'\x00'
    body += payload
    return packet(0x30 | (qos << 1), body)


def utf8(value):
    raw = value.encode()
    return struct.pack('!H', len(raw)) + raw


def flood(client, topic, version, count):
    one = mqtt_publish(topic, b'x', version)
    client.sock.settimeout(30)
    if client.websocket:
        # 掩码为 0 仍然是合法的客户端帧，整批一次写出。
        frame = bytes([0x82, 0x80 | len(one)]) + b'\x00\x00\x00\x00' + one
        client.sock.sendall(frame * count)
    else:
        client.sock.sendall(one * count)


def different_threads(broker, left, right):
    if broker.thread_of(left) == broker.thread_of(right):
        raise AssertionError('%s and %s share an event thread' % (left, right))


def fill_subscriber(broker, subscriber_id, publisher, topic, publisher_version):
    subscriber = Client(broker.port, rcvbuf=4096)
    connect(subscriber, subscriber_id, 5, 60)
    subscribe(subscriber, topic, 5, qos=1)
    connect(publisher, publisher.client_id, publisher_version, 60)
    different_threads(broker, subscriber_id, publisher.client_id)
    flood(publisher, topic, publisher_version, FLOOD)
    return subscriber


def expect_pubrec(client, reason, packet_id):
    header, body = client.read(2)
    if header != 0x50 or len(body) < 3 or body[2] != reason or int.from_bytes(body[:2], 'big') != packet_id:
        raise AssertionError('PUBREC 0x%02x %s, want id %d reason 0x%02x'
                             % (header, body.hex(), packet_id, reason))


def expect_v3_puback(client, packet_id):
    header, body = client.read(2)
    if header != 0x40 or body != struct.pack('!H', packet_id):
        raise AssertionError('v3 PUBACK 0x%02x %s, want id %d with no reason'
                             % (header, body.hex(), packet_id))


def expect_qos1_quota(publisher, topic, version, packet_id):
    # 灌满后订阅线程仍会把 pending 队列往发送槽里搬。探测碰到空位时先继续灌，
    # 直到这次 PUBACK 确实是配额拒绝。
    for _ in range(8):
        publish_qos(publisher, topic, b'q', version, 1, packet_id)
        header, body = publisher.read(2)
        if (header == 0x40 and len(body) >= 3 and body[2] == 0x97 and
                int.from_bytes(body[:2], 'big') == packet_id):
            return
        if (header == 0x40 and len(body) >= 3 and body[2] == 0x00 and
                int.from_bytes(body[:2], 'big') == packet_id):
            flood(publisher, topic, version, FLOOD)
            packet_id += 1
            continue
        raise AssertionError('PUBACK 0x%02x %s, want id %d reason 0x97'
                             % (header, body.hex(), packet_id))
    raise AssertionError('QoS 1 stayed accepted; thread queue did not stay full')


def ping(client, timeout=2):
    client.send(packet(0xC0, b''))
    header, body = client.read(timeout)
    if header != 0xD0 or body:
        raise AssertionError('PINGRESP 0x%02x %s' % (header, body.hex()))


class Publisher(Client):
    def __init__(self, port, client_id, websocket=False):
        self.client_id = client_id
        Client.__init__(self, port, websocket)


def all_targets_rejected_v5_qos1(binary):
    broker = Broker(binary, 2, 60, 10, monitor=True)
    try:
        publisher = Publisher(broker.port, 'pr3-full-pub')
        subscriber = None
        try:
            subscriber = fill_subscriber(broker, 'pr3-full-sub', publisher, 'pr3/full', 5)
            expect_qos1_quota(publisher, 'pr3/full', 5, 1)
            broker.wait_counter('publish_quota_nacks', 1, timeout=8)
        finally:
            publisher.close()
            if subscriber is not None:
                subscriber.close()
    finally:
        broker.close()


def all_targets_rejected_v5_qos2(binary):
    broker = Broker(binary, 2, 60, 10, monitor=True)
    try:
        publisher = Publisher(broker.port, 'pr3-full-pub')
        subscriber = None
        try:
            subscriber = fill_subscriber(broker, 'pr3-full-sub', publisher, 'pr3/full', 5)
            publish_qos(publisher, 'pr3/full', b'q', 5, 2, 7)
            expect_pubrec(publisher, 0x97, 7)
            publish_qos(publisher, 'pr3/full', b'q', 5, 2, 7)
            expect_pubrec(publisher, 0x97, 7)
            broker.wait_counter('publish_quota_nacks', 2, timeout=8)
        finally:
            publisher.close()
            if subscriber is not None:
                subscriber.close()
    finally:
        broker.close()


def all_targets_rejected_v311_ack(binary):
    broker = Broker(binary, 2, 60, 10, monitor=True)
    try:
        publisher = Publisher(broker.port, 'pr3-v3ack-pub')
        subscriber = None
        try:
            subscriber = fill_subscriber(broker, 'pr3-v3ack-sub', publisher, 'pr3/v3ack', 4)
            publish_qos(publisher, 'pr3/v3ack', b'q', 4, 1, 1)
            expect_v3_puback(publisher, 1)
            ping(publisher)
            broker.wait_counter('publish_quota_acked_v3', 1, timeout=8)
        finally:
            publisher.close()
            if subscriber is not None:
                subscriber.close()
    finally:
        broker.close()


def all_targets_rejected_v311_disconnect(binary):
    broker = Broker(binary, 2, 60, 10, monitor=True,
                    mqtt_overrides={'v3_quota_exceeded_action': 'disconnect'})
    try:
        publisher = Publisher(broker.port, 'pr3-v3disc-pub')
        subscriber = None
        try:
            subscriber = fill_subscriber(broker, 'pr3-v3disc-sub', publisher, 'pr3/v3disc', 4)
            # QoS 0 灌满后连接必须还在。断连只发生在随后的 QoS 1。
            ping(publisher, 5)
            publish_qos(publisher, 'pr3/v3disc', b'q', 4, 1, 9)
            publisher.expect_closed(2)
        finally:
            publisher.close()
            if subscriber is not None:
                subscriber.close()
    finally:
        broker.close()


def ws_all_targets_rejected_v311_disconnect(binary):
    broker = Broker(binary, 2, 60, 10, monitor=True,
                    mqtt_overrides={'v3_quota_exceeded_action': 'disconnect'})
    try:
        publisher = Publisher(broker.port, 'pr3-v3ws-pub', websocket=True)
        subscriber = None
        try:
            subscriber = fill_subscriber(broker, 'pr3-v3ws-sub', publisher, 'pr3/v3ws', 4)
            ping(publisher, 5)
            publish_qos(publisher, 'pr3/v3ws', b'q', 4, 1, 9)
            publisher.expect_closed(2)
        finally:
            publisher.close()
            if subscriber is not None:
                subscriber.close()
    finally:
        broker.close()


def no_subscribers_success(binary):
    broker = Broker(binary, 2, 60, 10, monitor=True)
    try:
        publisher = Client(broker.port)
        try:
            connect(publisher, 'pr3-none-pub', 5, 60)
            publish_qos(publisher, 'pr3/none', b'q', 5, 1, 1)
            expect_puback(publisher, 0x00)
        finally:
            publisher.close()
    finally:
        broker.close()


def ws_all_targets_rejected_v5(binary):
    broker = Broker(binary, 2, 60, 10, monitor=True)
    try:
        publisher = Publisher(broker.port, 'pr3-ws-pub', websocket=True)
        subscriber = None
        try:
            subscriber = fill_subscriber(broker, 'pr3-ws-sub', publisher, 'pr3/ws', 5)
            expect_qos1_quota(publisher, 'pr3/ws', 5, 1)
            broker.wait_counter('publish_quota_nacks', 1, timeout=8)
        finally:
            publisher.close()
            if subscriber is not None:
                subscriber.close()
    finally:
        broker.close()


def run(binary):
    all_targets_rejected_v5_qos1(binary)
    print('PASS all targets rejected v5 qos1', flush=True)
    all_targets_rejected_v5_qos2(binary)
    print('PASS all targets rejected v5 qos2', flush=True)
    all_targets_rejected_v311_ack(binary)
    print('PASS all targets rejected v3.1.1 ack', flush=True)
    all_targets_rejected_v311_disconnect(binary)
    print('PASS all targets rejected v3.1.1 disconnect', flush=True)
    ws_all_targets_rejected_v311_disconnect(binary)
    print('PASS websocket v3.1.1 qos0 stays and qos1 disconnects', flush=True)
    no_subscribers_success(binary)
    print('PASS no subscribers success', flush=True)
    ws_all_targets_rejected_v5(binary)
    print('PASS websocket all targets rejected v5', flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--broker', required=True)
    args = parser.parse_args()
    run(args.broker)


if __name__ == '__main__':
    main()
