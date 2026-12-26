#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <vector>
#include "mqtt_allocator.h"
#include "mqtt_buffer.h"
#include "mqtt_define.h"
#include "mqtt_parser.h"
#include "mqtt_protocol_handler.h"
#include "mqtt_router_rpc_client.h"
#include "mqtt_runtime.h"
#include "mqtt_session_manager_v2.h"
#include "mqtt_socket.h"
#include "mqtt_stl_allocator.h"

void test_publish_serialization_qos0()
{
  std::cout << "Testing PUBLISH serialization with QoS 0..." << std::endl;

  MQTTAllocator allocator("test_client", MQTTMemoryTag::MEM_TAG_CLIENT, 0);
  mqtt::MQTTParser parser(&allocator);
  mqtt::MQTTBuffer serialize_buffer(&allocator);

  mqtt::PublishPacket publish_packet(&allocator);
  publish_packet.type = mqtt::PacketType::PUBLISH;

  std::string topic = "test/topic";
  std::string payload = "Hello World";

  publish_packet.topic_name =
      mqtt::MQTTString(topic.begin(), topic.end(), mqtt::MQTTStrAllocator(&allocator));
  publish_packet.payload = mqtt::MQTTByteVector(payload.begin(), payload.end(),
                                                mqtt::MQTTSTLAllocator<uint8_t>(&allocator));
  publish_packet.qos = 0;
  publish_packet.retain = false;
  publish_packet.dup = false;
  publish_packet.packet_id = 0;

  int ret = parser.serialize_publish(&publish_packet, serialize_buffer);
  assert(ret == 0);
  assert(serialize_buffer.size() > 0);

  mqtt::Packet* parsed_packet = nullptr;
  ret = parser.parse_packet(serialize_buffer.data(), serialize_buffer.size(), &parsed_packet);
  assert(ret == 0);
  assert(parsed_packet != nullptr);
  assert(parsed_packet->type == mqtt::PacketType::PUBLISH);

  mqtt::PublishPacket* parsed_publish = static_cast<mqtt::PublishPacket*>(parsed_packet);
  assert(parsed_publish->qos == 0);
  assert(parsed_publish->packet_id == 0);
  assert(parsed_publish->retain == false);
  assert(parsed_publish->dup == false);

  std::string parsed_topic(parsed_publish->topic_name.begin(), parsed_publish->topic_name.end());
  assert(parsed_topic == topic);

  std::string parsed_payload(parsed_publish->payload.begin(), parsed_publish->payload.end());
  assert(parsed_payload == payload);

  std::cout << "QoS 0 serialization test passed - packet size: " << serialize_buffer.size()
            << " bytes" << std::endl;
}

void test_publish_serialization_qos1()
{
  std::cout << "Testing PUBLISH serialization with QoS 1..." << std::endl;

  MQTTAllocator allocator("test_client", MQTTMemoryTag::MEM_TAG_CLIENT, 0);
  mqtt::MQTTParser parser(&allocator);
  mqtt::MQTTBuffer serialize_buffer(&allocator);

  mqtt::PublishPacket publish_packet(&allocator);
  publish_packet.type = mqtt::PacketType::PUBLISH;

  std::string topic = "test/qos1";
  std::string payload = "QoS 1 Message";

  publish_packet.topic_name =
      mqtt::MQTTString(topic.begin(), topic.end(), mqtt::MQTTStrAllocator(&allocator));
  publish_packet.payload = mqtt::MQTTByteVector(payload.begin(), payload.end(),
                                                mqtt::MQTTSTLAllocator<uint8_t>(&allocator));
  publish_packet.qos = 1;
  publish_packet.retain = false;
  publish_packet.dup = false;
  publish_packet.packet_id = 1234;

  int ret = parser.serialize_publish(&publish_packet, serialize_buffer);
  assert(ret == 0);
  assert(serialize_buffer.size() > 0);

  mqtt::Packet* parsed_packet = nullptr;
  ret = parser.parse_packet(serialize_buffer.data(), serialize_buffer.size(), &parsed_packet);
  assert(ret == 0);
  assert(parsed_packet != nullptr);
  assert(parsed_packet->type == mqtt::PacketType::PUBLISH);

  mqtt::PublishPacket* parsed_publish = static_cast<mqtt::PublishPacket*>(parsed_packet);
  assert(parsed_publish->qos == 1);
  assert(parsed_publish->packet_id == 1234);
  assert(parsed_publish->retain == false);
  assert(parsed_publish->dup == false);

  std::string parsed_topic(parsed_publish->topic_name.begin(), parsed_publish->topic_name.end());
  assert(parsed_topic == topic);

  std::string parsed_payload(parsed_publish->payload.begin(), parsed_publish->payload.end());
  assert(parsed_payload == payload);

  std::cout << "QoS 1 serialization test passed - packet size: " << serialize_buffer.size()
            << " bytes" << std::endl;
}

void test_publish_serialization_qos2()
{
  std::cout << "Testing PUBLISH serialization with QoS 2..." << std::endl;

  MQTTAllocator allocator("test_client", MQTTMemoryTag::MEM_TAG_CLIENT, 0);
  mqtt::MQTTParser parser(&allocator);
  mqtt::MQTTBuffer serialize_buffer(&allocator);

  mqtt::PublishPacket publish_packet(&allocator);
  publish_packet.type = mqtt::PacketType::PUBLISH;

  std::string topic = "test/qos2";
  std::string payload = "QoS 2 Message";

  publish_packet.topic_name =
      mqtt::MQTTString(topic.begin(), topic.end(), mqtt::MQTTStrAllocator(&allocator));
  publish_packet.payload = mqtt::MQTTByteVector(payload.begin(), payload.end(),
                                                mqtt::MQTTSTLAllocator<uint8_t>(&allocator));
  publish_packet.qos = 2;
  publish_packet.retain = false;
  publish_packet.dup = false;
  publish_packet.packet_id = 5678;

  int ret = parser.serialize_publish(&publish_packet, serialize_buffer);
  assert(ret == 0);
  assert(serialize_buffer.size() > 0);

  mqtt::Packet* parsed_packet = nullptr;
  ret = parser.parse_packet(serialize_buffer.data(), serialize_buffer.size(), &parsed_packet);
  assert(ret == 0);
  assert(parsed_packet != nullptr);
  assert(parsed_packet->type == mqtt::PacketType::PUBLISH);

  mqtt::PublishPacket* parsed_publish = static_cast<mqtt::PublishPacket*>(parsed_packet);
  assert(parsed_publish->qos == 2);
  assert(parsed_publish->packet_id == 5678);
  assert(parsed_publish->retain == false);
  assert(parsed_publish->dup == false);

  std::string parsed_topic(parsed_publish->topic_name.begin(), parsed_publish->topic_name.end());
  assert(parsed_topic == topic);

  std::string parsed_payload(parsed_publish->payload.begin(), parsed_publish->payload.end());
  assert(parsed_payload == payload);

  std::cout << "QoS 2 serialization test passed - packet size: " << serialize_buffer.size()
            << " bytes" << std::endl;
}

void test_publish_serialization_with_retain()
{
  std::cout << "Testing PUBLISH serialization with retain flag..." << std::endl;

  MQTTAllocator allocator("test_client", MQTTMemoryTag::MEM_TAG_CLIENT, 0);
  mqtt::MQTTParser parser(&allocator);
  mqtt::MQTTBuffer serialize_buffer(&allocator);

  mqtt::PublishPacket publish_packet(&allocator);
  publish_packet.type = mqtt::PacketType::PUBLISH;

  std::string topic = "test/retain";
  std::string payload = "Retained Message";

  publish_packet.topic_name =
      mqtt::MQTTString(topic.begin(), topic.end(), mqtt::MQTTStrAllocator(&allocator));
  publish_packet.payload = mqtt::MQTTByteVector(payload.begin(), payload.end(),
                                                mqtt::MQTTSTLAllocator<uint8_t>(&allocator));
  publish_packet.qos = 0;
  publish_packet.retain = true;
  publish_packet.dup = false;
  publish_packet.packet_id = 0;

  int ret = parser.serialize_publish(&publish_packet, serialize_buffer);
  assert(ret == 0);
  assert(serialize_buffer.size() > 0);

  mqtt::Packet* parsed_packet = nullptr;
  ret = parser.parse_packet(serialize_buffer.data(), serialize_buffer.size(), &parsed_packet);
  assert(ret == 0);
  assert(parsed_packet != nullptr);
  assert(parsed_packet->type == mqtt::PacketType::PUBLISH);

  mqtt::PublishPacket* parsed_publish = static_cast<mqtt::PublishPacket*>(parsed_packet);
  assert(parsed_publish->qos == 0);
  assert(parsed_publish->retain == true);
  assert(parsed_publish->dup == false);

  std::string parsed_topic(parsed_publish->topic_name.begin(), parsed_publish->topic_name.end());
  assert(parsed_topic == topic);

  std::string parsed_payload(parsed_publish->payload.begin(), parsed_publish->payload.end());
  assert(parsed_payload == payload);

  std::cout << "Retain flag serialization test passed - packet size: " << serialize_buffer.size()
            << " bytes" << std::endl;
}

void test_publish_serialization_with_dup()
{
  std::cout << "Testing PUBLISH serialization with dup flag..." << std::endl;

  MQTTAllocator allocator("test_client", MQTTMemoryTag::MEM_TAG_CLIENT, 0);
  mqtt::MQTTParser parser(&allocator);
  mqtt::MQTTBuffer serialize_buffer(&allocator);

  mqtt::PublishPacket publish_packet(&allocator);
  publish_packet.type = mqtt::PacketType::PUBLISH;

  std::string topic = "test/dup";
  std::string payload = "Duplicate Message";

  publish_packet.topic_name =
      mqtt::MQTTString(topic.begin(), topic.end(), mqtt::MQTTStrAllocator(&allocator));
  publish_packet.payload = mqtt::MQTTByteVector(payload.begin(), payload.end(),
                                                mqtt::MQTTSTLAllocator<uint8_t>(&allocator));
  publish_packet.qos = 1;
  publish_packet.retain = false;
  publish_packet.dup = true;
  publish_packet.packet_id = 9999;

  int ret = parser.serialize_publish(&publish_packet, serialize_buffer);
  assert(ret == 0);
  assert(serialize_buffer.size() > 0);

  mqtt::Packet* parsed_packet = nullptr;
  ret = parser.parse_packet(serialize_buffer.data(), serialize_buffer.size(), &parsed_packet);
  assert(ret == 0);
  assert(parsed_packet != nullptr);
  assert(parsed_packet->type == mqtt::PacketType::PUBLISH);

  mqtt::PublishPacket* parsed_publish = static_cast<mqtt::PublishPacket*>(parsed_packet);
  assert(parsed_publish->qos == 1);
  assert(parsed_publish->packet_id == 9999);
  assert(parsed_publish->retain == false);
  assert(parsed_publish->dup == true);

  std::string parsed_topic(parsed_publish->topic_name.begin(), parsed_publish->topic_name.end());
  assert(parsed_topic == topic);

  std::string parsed_payload(parsed_publish->payload.begin(), parsed_publish->payload.end());
  assert(parsed_payload == payload);

  std::cout << "Dup flag serialization test passed - packet size: " << serialize_buffer.size()
            << " bytes" << std::endl;
}

void test_publish_serialization_empty_payload()
{
  std::cout << "Testing PUBLISH serialization with empty payload..." << std::endl;

  MQTTAllocator allocator("test_client", MQTTMemoryTag::MEM_TAG_CLIENT, 0);
  mqtt::MQTTParser parser(&allocator);
  mqtt::MQTTBuffer serialize_buffer(&allocator);

  mqtt::PublishPacket publish_packet(&allocator);
  publish_packet.type = mqtt::PacketType::PUBLISH;

  std::string topic = "test/empty";
  std::string payload = "";

  publish_packet.topic_name =
      mqtt::MQTTString(topic.begin(), topic.end(), mqtt::MQTTStrAllocator(&allocator));
  publish_packet.payload = mqtt::MQTTByteVector(payload.begin(), payload.end(),
                                                mqtt::MQTTSTLAllocator<uint8_t>(&allocator));
  publish_packet.qos = 0;
  publish_packet.retain = false;
  publish_packet.dup = false;
  publish_packet.packet_id = 0;

  int ret = parser.serialize_publish(&publish_packet, serialize_buffer);
  assert(ret == 0);
  assert(serialize_buffer.size() > 0);

  mqtt::Packet* parsed_packet = nullptr;
  ret = parser.parse_packet(serialize_buffer.data(), serialize_buffer.size(), &parsed_packet);
  assert(ret == 0);
  assert(parsed_packet != nullptr);
  assert(parsed_packet->type == mqtt::PacketType::PUBLISH);

  mqtt::PublishPacket* parsed_publish = static_cast<mqtt::PublishPacket*>(parsed_packet);
  assert(parsed_publish->qos == 0);
  assert(parsed_publish->payload.empty());

  std::string parsed_topic(parsed_publish->topic_name.begin(), parsed_publish->topic_name.end());
  assert(parsed_topic == topic);

  std::cout << "Empty payload serialization test passed - packet size: " << serialize_buffer.size()
            << " bytes" << std::endl;
}

void test_publish_serialization_large_payload()
{
  std::cout << "Testing PUBLISH serialization with large payload..." << std::endl;

  MQTTAllocator allocator("test_client", MQTTMemoryTag::MEM_TAG_CLIENT, 0);
  mqtt::MQTTParser parser(&allocator);
  mqtt::MQTTBuffer serialize_buffer(&allocator);

  mqtt::PublishPacket publish_packet(&allocator);
  publish_packet.type = mqtt::PacketType::PUBLISH;

  std::string topic = "test/large";

  std::string payload;
  payload.reserve(1024);
  for (int i = 0; i < 1024; i++) {
    payload += static_cast<char>('A' + (i % 26));
  }

  publish_packet.topic_name =
      mqtt::MQTTString(topic.begin(), topic.end(), mqtt::MQTTStrAllocator(&allocator));
  publish_packet.payload = mqtt::MQTTByteVector(payload.begin(), payload.end(),
                                                mqtt::MQTTSTLAllocator<uint8_t>(&allocator));
  publish_packet.qos = 1;
  publish_packet.retain = false;
  publish_packet.dup = false;
  publish_packet.packet_id = 12345;

  int ret = parser.serialize_publish(&publish_packet, serialize_buffer);
  assert(ret == 0);
  assert(serialize_buffer.size() > 0);

  mqtt::Packet* parsed_packet = nullptr;
  ret = parser.parse_packet(serialize_buffer.data(), serialize_buffer.size(), &parsed_packet);
  assert(ret == 0);
  assert(parsed_packet != nullptr);
  assert(parsed_packet->type == mqtt::PacketType::PUBLISH);

  mqtt::PublishPacket* parsed_publish = static_cast<mqtt::PublishPacket*>(parsed_packet);
  assert(parsed_publish->qos == 1);
  assert(parsed_publish->packet_id == 12345);
  assert(parsed_publish->payload.size() == 1024);

  std::string parsed_topic(parsed_publish->topic_name.begin(), parsed_publish->topic_name.end());
  assert(parsed_topic == topic);

  std::string parsed_payload(parsed_publish->payload.begin(), parsed_publish->payload.end());
  assert(parsed_payload == payload);
  assert(parsed_payload.size() == 1024);

  std::cout << "Large payload serialization test passed - packet size: " << serialize_buffer.size()
            << " bytes, payload size: " << parsed_payload.size() << " bytes" << std::endl;
}

static void drain_socket(int fd)
{
  char buf[4096];
  while (true) {
    ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n <= 0) {
      break;
    }
  }
}

void test_allocated_packet_nested_publish_returns_to_baseline()
{
  std::cout << "Testing AllocatedPacket nested PublishPacket returns allocator to baseline..."
            << std::endl;

  MQTTAllocator allocator("allocated_packet_nested", MQTTMemoryTag::MEM_TAG_CLIENT, 0);
  const size_t baseline = allocator.get_memory_usage();

  {
    mqtt::AllocatedPacket<mqtt::PublishPacket> packet(&allocator);
    assert(packet);

    const std::string topic = "sensors/temperature/living-room/zone-alpha";
    const std::string payload(256, 'P');
    packet->topic_name =
        mqtt::MQTTString(topic.begin(), topic.end(), mqtt::MQTTStrAllocator(&allocator));
    packet->payload = mqtt::MQTTByteVector(payload.begin(), payload.end(),
                                           mqtt::MQTTSTLAllocator<uint8_t>(&allocator));
    assert(allocator.get_memory_usage() > baseline);
  }

  assert(allocator.get_memory_usage() == baseline);
  std::cout << "AllocatedPacket nested PublishPacket baseline test passed" << std::endl;
}

void test_send_publish_socketpair_allocator_unchanged()
{
  std::cout << "Testing two send_publish calls over socketpair leave allocator usage unchanged..."
            << std::endl;

  int fds[2] = {-1, -1};
  int pair_ret = ::socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
  assert(pair_ret == 0);

  MQTTAllocator allocator("send_publish_socketpair", MQTTMemoryTag::MEM_TAG_CLIENT, 0);
  MQTTSocket sock(fds[0]);
  mqtt::MQTTProtocolHandler handler(&allocator);
  int init_ret = handler.init(&sock, "127.0.0.1", 1883);
  assert(init_ret == MQ_SUCCESS);

  const std::string topic_str = "test/allocated-packet/send-publish";
  const std::string payload_str(128, 'x');
  mqtt::MQTTString topic(topic_str.begin(), topic_str.end(), mqtt::MQTTStrAllocator(&allocator));
  mqtt::MQTTByteVector payload(payload_str.begin(), payload_str.end(),
                               mqtt::MQTTSTLAllocator<uint8_t>(&allocator));

  int send_ret = handler.send_publish(topic, payload, 0, false, false);
  assert(send_ret == MQ_SUCCESS);
  drain_socket(fds[1]);

  const size_t baseline = allocator.get_memory_usage();

  send_ret = handler.send_publish(topic, payload, 0, false, false);
  assert(send_ret == MQ_SUCCESS);
  drain_socket(fds[1]);
  send_ret = handler.send_publish(topic, payload, 0, false, false);
  assert(send_ret == MQ_SUCCESS);
  drain_socket(fds[1]);

  assert(allocator.get_memory_usage() == baseline);

  ::close(fds[1]);
  fds[1] = -1;
  std::cout << "Two send_publish socketpair allocator test passed (baseline: " << baseline
            << " bytes)" << std::endl;
}

void on_qos0_lock_alarm(int)
{
  _exit(99);
}

void test_try_send_publish_qos0_bad_alloc_releases_write_lock()
{
  std::cout << "Testing try_send_publish_qos0 bad_alloc releases the write lock..." << std::endl;

  int fds[2] = {-1, -1};
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

  MQTTAllocator allocator("qos0_bad_alloc", MQTTMemoryTag::MEM_TAG_CLIENT, 64 * 1024);
  MQTTSocket sock(fds[0]);
  sock.set_nonblocking();
  mqtt::MQTTProtocolHandler handler(&allocator);
  assert(handler.init(&sock, "127.0.0.1", 1883) == MQ_SUCCESS);
  std::shared_ptr<mqtt::SessionQueueBudget> budget(new mqtt::SessionQueueBudget());
  handler.set_queue_budget(budget);

  const std::string topic_str = "test/qos0-bad-alloc";
  const std::string payload_str(32, 'q');
  mqtt::MQTTString topic(topic_str.begin(), topic_str.end(), mqtt::MQTTStrAllocator(&allocator));
  mqtt::MQTTByteVector payload(payload_str.begin(), payload_str.end(),
                               mqtt::MQTTSTLAllocator<uint8_t>(&allocator));
  mqtt::Properties empty_props(&allocator);
  assert(handler.try_send_publish_qos0(topic, payload, false, empty_props) == MQ_SUCCESS);
  drain_socket(fds[1]);

  handler.observe_client_flow(5, 65535, 128);
  MQTTAllocator unlimited("qos0_bad_alloc_src", MQTTMemoryTag::MEM_TAG_CLIENT, 0);
  mqtt::Properties heavy(&unlimited);
  const std::string huge(256, 'u');
  heavy.user_properties.emplace_back(
      mqtt::MQTTString("k", mqtt::MQTTStrAllocator(&unlimited)),
      mqtt::MQTTString(huge.begin(), huge.end(), mqtt::MQTTStrAllocator(&unlimited)));
  const size_t remain = allocator.get_memory_limit() - allocator.get_memory_usage();
  void* hold = remain > 0 ? allocator.allocate(remain) : NULL;
  assert(hold != NULL || remain == 0);

  ::signal(SIGALRM, on_qos0_lock_alarm);
  ::alarm(3);
  const int qos0_ret = handler.try_send_publish_qos0(topic, payload, false, heavy);
  if (hold != NULL) {
    allocator.deallocate(hold, remain);
  }
  assert(qos0_ret == MQ_ERR_MEMORY_ALLOC);
  assert(!sock.is_connected());

  const int send_ret = handler.send_publish(topic, payload, 0, false, false);
  ::alarm(0);
  assert(send_ret != MQ_SUCCESS);
  assert(budget->send_blocked.load() == 0);

  ::close(fds[1]);
  std::cout << "try_send_publish_qos0 bad_alloc write-lock test passed" << std::endl;
}

void test_slow_reader_deadline_and_close()
{
  for (bool cancel : {false, true}) {
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    MQTTSocket socket(fds[0]);
    socket.set_nonblocking();
    socket.set_buffer_size(4096, 4096);
    struct Send
    {
      MQTTSocket* socket;
      int result = MQ_SUCCESS;
      std::vector<uint8_t> payload = std::vector<uint8_t>(1024 * 1024, 'x');
    } send{&socket};
    auto started = std::chrono::steady_clock::now();
    auto task = mqtt::runtime::current_runtime().spawn(
        [](void* arg) -> void* {
          auto& send = *static_cast<Send*>(arg);
          send.result = send.socket->send(send.payload.data(), send.payload.size(), 150);
          return nullptr;
        },
        &send);
    assert(!task.is_finished());
    if (cancel)
      socket.close();
    assert(task.join(1000) == 0);
    auto elapsed = std::chrono::steady_clock::now() - started;
    assert(send.result != MQ_SUCCESS && !socket.is_connected());
    assert(elapsed < std::chrono::milliseconds(800));
    if (!cancel)
      assert(elapsed >= std::chrono::milliseconds(100));
    close(fds[1]);
  }
  std::cout << "Slow reader send deadline and cancellation passed" << std::endl;
}

class RejectSubscriptionRouter : public MQTTRouterRpcClient
{
 public:
  explicit RejectSubscriptionRouter(MQTTAllocator* allocator)
      : MQTTRouterRpcClient(allocator, RpcClientConfig())
  {
  }
  int subscribe(const SubscribeRequest&) override { return MQ_ERR_ROUTER_PROTOCOL; }
  int client_disconnect_async(const ClientDisconnectRequest&) override { return MQ_SUCCESS; }
};

void test_persistent_connection_has_one_packet_id_owner()
{
  char root[] = "/tmp/mqtts-live-guard-XXXXXX";
  if (!mkdtemp(root)) {
    throw std::runtime_error("mkdtemp failed");
  }
  {
    mqtt::GlobalSessionManager manager;
    assert(manager.pre_register_threads(1) == MQ_SUCCESS);
    assert(manager.register_thread_manager(std::this_thread::get_id()));
    assert(manager.finalize_thread_registration() == MQ_SUCCESS);
    mqtt::PersistenceConfig config;
    config.enabled = true;
    config.path = std::string(root) + "/journal";
    manager.configure_persistence(config);
    struct Context
    {
      mqtt::GlobalSessionManager* manager;
    } context{&manager};
    auto task = mqtt::runtime::current_runtime().spawn(
        [](void* arg) -> void* {
          auto& context = *static_cast<Context*>(arg);
          int fds[2];
          if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
            throw std::runtime_error("socketpair failed");
          }
          MQTTAllocator allocator("persistent_live_guard", MQTTMemoryTag::MEM_TAG_CLIENT);
          MQTTSocket socket(fds[0]);
          socket.set_nonblocking();
          mqtt::MQTTProtocolHandler handler(&allocator);
          handler.set_session_manager(context.manager);
          assert(handler.init(&socket, "127.0.0.1", 1883) == MQ_SUCCESS);
          mqtt::ConnectPacket connect(&allocator);
          connect.protocol_name = "MQTT";
          connect.protocol_version = 5;
          connect.client_id = "persistent-reader";
          connect.username = "owner";
          connect.flags.clean_start = true;
          connect.properties.session_expiry_interval = 60;
          assert(handler.handle_connect(&connect) == MQ_SUCCESS);
          drain_socket(fds[1]);
          mqtt::MQTTString topic("guard/topic", mqtt::MQTTStrAllocator(&allocator));
          mqtt::MQTTByteVector data{mqtt::MQTTSTLAllocator<uint8_t>(&allocator)};
          data.push_back('x');
          assert(handler.send_publish(topic, data, 1) == MQ_ERR_PUBLISH_QOS);
          assert(handler.send_publish(topic, data, 2) == MQ_ERR_PUBLISH_QOS);
          char byte;
          assert(recv(fds[1], &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN);
          assert(handler.send_publish(topic, data, 0) == MQ_SUCCESS);
          drain_socket(fds[1]);
          mqtt::SubscribePacket subscribe(&allocator);
          subscribe.packet_id = 1;
          subscribe.subscriptions.emplace_back(topic, 1);
          assert(handler.handle_subscribe(&subscribe) == MQ_SUCCESS);
          drain_socket(fds[1]);
          ClusterConfig cluster;
          cluster.cluster_enabled = true;
          cluster.server_id = "fixture";
          cluster.server_token = "fixture-token";
          cluster.forwarding_host = "127.0.0.1";
          cluster.forwarding_port = 29091;
          assert(context.manager->set_cluster_config(cluster) == MQ_SUCCESS);
          context.manager->set_router_client(std::unique_ptr<MQTTRouterRpcClient>(
              new RejectSubscriptionRouter(context.manager->get_allocator())));
          subscribe.packet_id = 2;
          subscribe.subscriptions.front().options.qos = 0;
          assert(handler.handle_subscribe(&subscribe) == MQ_SUCCESS);
          uint8_t reply[128];
          int count = recv(fds[1], reply, sizeof(reply), MSG_DONTWAIT);
          assert(count > 0 && reply[0] == 0x90 && reply[count - 1] == 0x80);
          mqtt::MQTTVector<mqtt::MQTTString> filters{
              mqtt::MQTTSTLAllocator<mqtt::MQTTString>(&allocator)};
          assert(handler.get_subscriptions(filters) == MQ_SUCCESS && filters.size() == 1);
          std::vector<mqtt::SubscriberInfo> subscribers;
          assert(context.manager->find_topic_subscribers(topic, subscribers) == MQ_SUCCESS);
          assert(subscribers.size() == 1 && subscribers[0].qos == 1);
          close(fds[1]);
          return nullptr;
        },
        &context);
    assert(task.join(2000) == 0);
    auto resumed = manager.durable_store()->connect("persistent-reader", "owner", false, 60);
    assert(resumed.ok && resumed.subscriptions.size() == 1 &&
           resumed.subscriptions[0].second.qos == 1);
    assert(!resumed.subscriptions[0].second.no_local);
    assert(!resumed.subscriptions[0].second.retain_as_published);
    assert(resumed.subscriptions[0].second.retain_handling == 0);
  }
  std::filesystem::remove_all(root);
  std::cout << "Persistent connections reject alternate live QoS packet IDs" << std::endl;
}

int main()
{
  std::cout << "Starting MQTT PUBLISH packet serialization tests\n" << std::endl;

  try {
    test_publish_serialization_qos0();
    test_publish_serialization_qos1();
    test_publish_serialization_qos2();
    test_publish_serialization_with_retain();
    test_publish_serialization_with_dup();
    test_publish_serialization_empty_payload();
    test_publish_serialization_large_payload();
    test_allocated_packet_nested_publish_returns_to_baseline();
    test_send_publish_socketpair_allocator_unchanged();
    test_try_send_publish_qos0_bad_alloc_releases_write_lock();
    test_slow_reader_deadline_and_close();
    test_persistent_connection_has_one_packet_id_owner();

    std::cout << "\nAll PUBLISH serialization tests passed!" << std::endl;
    std::cout << "This verifies that MQTTProtocolHandler::send_publish() correctly serializes "
                 "PUBLISH packets."
              << std::endl;
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "\nTest failed: " << e.what() << std::endl;
    return 1;
  }
}
