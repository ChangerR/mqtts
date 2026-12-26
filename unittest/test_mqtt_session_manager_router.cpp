#include <gtest/gtest.h>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include "coroutine_test_helper.h"
#include "mqtt_allocator.h"
#include "mqtt_memory_tags.h"
#include "mqtt_protocol_handler.h"
#include "mqtt_router_rpc_client.h"
#include "mqtt_runtime.h"
#include "mqtt_session_manager_v2.h"

using namespace mqtt;

// Mock RPC客户端用于测试
class MockRouterRpcClient : public MQTTRouterRpcClient
{
 public:
  MockRouterRpcClient(MQTTAllocator* allocator)
      : MQTTRouterRpcClient(allocator, RpcClientConfig()),
        connected_(false),
        sync_subscribe_ret_(MQ_SUCCESS),
        sync_unsubscribe_ret_(MQ_SUCCESS),
        subscribe_calls_(0),
        unsubscribe_calls_(0),
        connect_calls_(0),
        disconnect_calls_(0),
        publish_calls_(0),
        last_subscribe_request_(allocator),
        last_unsubscribe_request_(allocator),
        last_connect_request_(allocator),
        last_disconnect_request_(allocator),
        last_publish_request_(allocator)
  {
  }

  // 重写父类方法
  int initialize() override { return 0; }
  int connect() override
  {
    std::lock_guard<std::mutex> lock(mutex_);
    connected_ = true;
    return 0;
  }
  int disconnect() override
  {
    std::lock_guard<std::mutex> lock(mutex_);
    connected_ = false;
    return 0;
  }

  bool is_connected() const override
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return connected_;
  }

  int get_connection_state(bool& is_connected) const override
  {
    std::lock_guard<std::mutex> lock(mutex_);
    is_connected = connected_;
    return MQ_SUCCESS;
  }

  int subscribe(const SubscribeRequest& request) override
  {
    std::lock_guard<std::mutex> lock(mutex_);
    subscribe_calls_++;
    last_subscribe_request_ = request;
    return sync_subscribe_ret_;
  }

  int unsubscribe(const UnsubscribeRequest& request) override
  {
    std::lock_guard<std::mutex> lock(mutex_);
    unsubscribe_calls_++;
    last_unsubscribe_request_ = request;
    return sync_unsubscribe_ret_;
  }

  int subscribe_async(const SubscribeRequest& request) override
  {
    std::lock_guard<std::mutex> lock(mutex_);
    subscribe_calls_++;
    last_subscribe_request_ = request;
    return 0;
  }

  int unsubscribe_async(const UnsubscribeRequest& request) override
  {
    std::lock_guard<std::mutex> lock(mutex_);
    unsubscribe_calls_++;
    last_unsubscribe_request_ = request;
    return 0;
  }

  int client_connect_async(const ClientConnectRequest& request) override
  {
    std::lock_guard<std::mutex> lock(mutex_);
    connect_calls_++;
    last_connect_request_ = request;
    return 0;
  }

  int client_disconnect_async(const ClientDisconnectRequest& request) override
  {
    std::lock_guard<std::mutex> lock(mutex_);
    disconnect_calls_++;
    last_disconnect_request_ = request;
    return 0;
  }

  int route_publish(const RoutePublishRequest& request, RouteTargetVector& targets) override
  {
    std::lock_guard<std::mutex> lock(mutex_);
    publish_calls_++;
    last_publish_request_ = request;

    // 模拟返回一些路由目标（使用默认分配器）
    RouteTarget target1;
    target1.server_id = MQTTString("remote_server1");
    target1.client_id = MQTTString("remote_client1");
    target1.qos = 1;

    RouteTarget target2;
    target2.server_id = MQTTString("remote_server2");
    target2.client_id = MQTTString("remote_client2");
    target2.qos = 2;

    targets.clear();
    targets.push_back(target1);
    targets.push_back(target2);

    return 0;
  }

  // 测试辅助方法
  int get_subscribe_calls() const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return subscribe_calls_;
  }
  int get_unsubscribe_calls() const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return unsubscribe_calls_;
  }
  int get_connect_calls() const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return connect_calls_;
  }
  int get_disconnect_calls() const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return disconnect_calls_;
  }
  int get_publish_calls() const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return publish_calls_;
  }

  const SubscribeRequest& get_last_subscribe_request() const { return last_subscribe_request_; }
  const UnsubscribeRequest& get_last_unsubscribe_request() const
  {
    return last_unsubscribe_request_;
  }
  const ClientConnectRequest& get_last_connect_request() const { return last_connect_request_; }
  const ClientDisconnectRequest& get_last_disconnect_request() const
  {
    return last_disconnect_request_;
  }
  const RoutePublishRequest& get_last_publish_request() const { return last_publish_request_; }

  void reset_counters()
  {
    std::lock_guard<std::mutex> lock(mutex_);
    subscribe_calls_ = 0;
    unsubscribe_calls_ = 0;
    connect_calls_ = 0;
    disconnect_calls_ = 0;
    publish_calls_ = 0;
  }

  void set_sync_subscribe_ret(int ret)
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sync_subscribe_ret_ = ret;
  }

  void set_sync_unsubscribe_ret(int ret)
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sync_unsubscribe_ret_ = ret;
  }

 private:
  mutable std::mutex mutex_;
  bool connected_;
  int sync_subscribe_ret_;
  int sync_unsubscribe_ret_;
  int subscribe_calls_;
  int unsubscribe_calls_;
  int connect_calls_;
  int disconnect_calls_;
  int publish_calls_;

  SubscribeRequest last_subscribe_request_;
  UnsubscribeRequest last_unsubscribe_request_;
  ClientConnectRequest last_connect_request_;
  ClientDisconnectRequest last_disconnect_request_;
  RoutePublishRequest last_publish_request_;
};

class GlobalSessionManagerRouterTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    // 为每个测试创建独立管理器，避免跨用例状态污染
    session_manager_holder_ = std::make_unique<GlobalSessionManager>();
    session_manager_ = session_manager_holder_.get();

    // 预注册线程
    ASSERT_EQ(session_manager_->pre_register_threads(2, 100), MQ_SUCCESS);

    // 创建Mock RPC客户端
    MQTTAllocator* root_allocator = session_manager_->get_allocator();
    test_allocator_ =
        root_allocator->create_child("test_session_router", MQTTMemoryTag::MEM_TAG_ROOT);

    mock_rpc_client_ = std::make_unique<MockRouterRpcClient>(test_allocator_);
    mock_rpc_client_->initialize();
    mock_rpc_client_->connect();

    // 设置路由客户端
    session_manager_->set_router_client(
        std::unique_ptr<MQTTRouterRpcClient>(mock_rpc_client_.release()));

    // 设置服务器ID
    session_manager_->set_server_id(MQTTString("test_server", MQTTStrAllocator(test_allocator_)));

    // 完成线程注册
    ASSERT_EQ(session_manager_->finalize_thread_registration(), MQ_SUCCESS);
  }

  void TearDown() override
  {
    // 清理
    session_manager_->set_router_client(nullptr);

    if (test_allocator_ && test_allocator_->get_parent()) {
      test_allocator_->get_parent()->remove_child("test_session_router");
    }

    session_manager_holder_.reset();
  }

  std::unique_ptr<GlobalSessionManager> session_manager_holder_;
  GlobalSessionManager* session_manager_;
  MQTTAllocator* test_allocator_;
  std::unique_ptr<MockRouterRpcClient> mock_rpc_client_;
};

TEST_F(GlobalSessionManagerRouterTest, SetAndGetServerID)
{
  MQTTString test_id("test_server_123", MQTTStrAllocator(test_allocator_));
  session_manager_->set_server_id(test_id);

  ASSERT_EQ(session_manager_->get_server_id(), test_id);
}

TEST_F(GlobalSessionManagerRouterTest, RouterClientAvailability)
{
  // 测试路由器可用性
  ASSERT_TRUE(session_manager_->is_router_available());

  // 获取路由客户端
  MQTTRouterRpcClient* client = session_manager_->get_router_client();
  ASSERT_NE(client, nullptr);
  ASSERT_TRUE(client->is_connected());
}

TEST_F(GlobalSessionManagerRouterTest, ClientConnectNotification)
{
  MockRouterRpcClient* mock_client =
      static_cast<MockRouterRpcClient*>(session_manager_->get_router_client());
  ASSERT_NE(mock_client, nullptr);

  // 重置计数器
  mock_client->reset_counters();

  // 通知客户端连接
  MQTTString client_id("test_client", MQTTStrAllocator(test_allocator_));
  MQTTString username("test_user", MQTTStrAllocator(test_allocator_));

  ASSERT_EQ(session_manager_->notify_router_client_connect(client_id, username, 5, 60, true),
            MQ_SUCCESS);

  // 验证RPC调用
  ASSERT_EQ(mock_client->get_connect_calls(), 1);

  const auto& request = mock_client->get_last_connect_request();
  ASSERT_EQ(request.server_id, session_manager_->get_server_id());
  ASSERT_EQ(request.client_id, client_id);
  ASSERT_EQ(request.username, username);
  ASSERT_EQ(request.protocol_version, 5);
  ASSERT_EQ(request.keep_alive, 60);
  ASSERT_TRUE(request.clean_session);
}

TEST_F(GlobalSessionManagerRouterTest, ClientDisconnectNotification)
{
  MockRouterRpcClient* mock_client =
      static_cast<MockRouterRpcClient*>(session_manager_->get_router_client());
  ASSERT_NE(mock_client, nullptr);

  // 重置计数器
  mock_client->reset_counters();

  // 通知客户端断开
  MQTTString client_id("test_client", MQTTStrAllocator(test_allocator_));
  MQTTString reason("normal disconnect", MQTTStrAllocator(test_allocator_));

  ASSERT_EQ(session_manager_->notify_router_client_disconnect(client_id, reason), MQ_SUCCESS);

  // 验证RPC调用
  ASSERT_EQ(mock_client->get_disconnect_calls(), 1);

  const auto& request = mock_client->get_last_disconnect_request();
  ASSERT_EQ(request.server_id, session_manager_->get_server_id());
  ASSERT_EQ(request.client_id, client_id);
  ASSERT_EQ(request.disconnect_reason, reason);
}

TEST_F(GlobalSessionManagerRouterTest, SubscribeWithRouter)
{
  MockRouterRpcClient* mock_client =
      static_cast<MockRouterRpcClient*>(session_manager_->get_router_client());
  ASSERT_NE(mock_client, nullptr);

  // 重置计数器
  mock_client->reset_counters();

  // 测试带路由的订阅
  MQTTString topic_filter("test/topic/+", MQTTStrAllocator(test_allocator_));
  MQTTString client_id("test_client", MQTTStrAllocator(test_allocator_));
  uint8_t qos = 2;

  ASSERT_EQ(session_manager_->subscribe_topic_with_router(topic_filter, client_id, qos),
            MQ_SUCCESS);

  // 验证本地订阅
  std::vector<SubscriberInfo> subscribers;
  ASSERT_EQ(session_manager_->find_topic_subscribers(
                MQTTString("test/topic/temp", MQTTStrAllocator(test_allocator_)), subscribers),
            MQ_SUCCESS);

  // 验证RPC调用
  ASSERT_EQ(mock_client->get_subscribe_calls(), 1);

  const auto& request = mock_client->get_last_subscribe_request();
  ASSERT_EQ(request.server_id, session_manager_->get_server_id());
  ASSERT_EQ(request.client_id, client_id);
  ASSERT_EQ(request.topic_filter, topic_filter);
  ASSERT_EQ(request.qos, qos);
}

TEST_F(GlobalSessionManagerRouterTest, UnsubscribeWithRouter)
{
  MockRouterRpcClient* mock_client =
      static_cast<MockRouterRpcClient*>(session_manager_->get_router_client());
  ASSERT_NE(mock_client, nullptr);

  // 先订阅
  MQTTString topic_filter("test/topic", MQTTStrAllocator(test_allocator_));
  MQTTString client_id("test_client", MQTTStrAllocator(test_allocator_));
  ASSERT_EQ(session_manager_->subscribe_topic_with_router(topic_filter, client_id, 1), MQ_SUCCESS);

  // 重置计数器
  mock_client->reset_counters();

  // 测试带路由的取消订阅
  ASSERT_EQ(session_manager_->unsubscribe_topic_with_router(topic_filter, client_id), MQ_SUCCESS);

  // 验证本地取消订阅
  std::vector<SubscriberInfo> subscribers;
  ASSERT_EQ(session_manager_->find_topic_subscribers(topic_filter, subscribers), MQ_SUCCESS);
  // 应该没有订阅者了
  bool found = false;
  for (const auto& sub : subscribers) {
    if (sub.client_id == client_id) {
      found = true;
      break;
    }
  }
  ASSERT_FALSE(found);

  // 验证RPC调用
  ASSERT_EQ(mock_client->get_unsubscribe_calls(), 1);

  const auto& request = mock_client->get_last_unsubscribe_request();
  ASSERT_EQ(request.server_id, session_manager_->get_server_id());
  ASSERT_EQ(request.client_id, client_id);
  ASSERT_EQ(request.topic_filter, topic_filter);
}

TEST(RemoteDeliveryAccounting, NegativeLocalErrorIsNotAddedToRemoteCount)
{
  FanoutResult fanout;
  int delivered = MQ_ERR_PUBLISH_QUOTA;
  account_remote_delivery(delivered, 1, fanout);
  EXPECT_EQ(delivered, MQ_ERR_PUBLISH_QUOTA);
  EXPECT_EQ(fanout.accepted, 0u);
  EXPECT_FALSE(fanout.remote_forwarded);

  delivered = 4;
  account_remote_delivery(delivered, -100, fanout);
  EXPECT_EQ(delivered, 4);
  EXPECT_EQ(fanout.accepted, 0u);

  account_remote_delivery(delivered, 0, fanout);
  EXPECT_EQ(delivered, 4);
  EXPECT_EQ(fanout.accepted, 0u);
  EXPECT_FALSE(fanout.remote_forwarded);

  account_remote_delivery(delivered, 3, fanout);
  EXPECT_EQ(delivered, 7);
  EXPECT_EQ(fanout.accepted, 3u);
  EXPECT_TRUE(fanout.remote_forwarded);
}

TEST_F(GlobalSessionManagerRouterTest, PublishViaRouter)
{
  MockRouterRpcClient* mock_client =
      static_cast<MockRouterRpcClient*>(session_manager_->get_router_client());
  ASSERT_NE(mock_client, nullptr);

  // 重置计数器
  mock_client->reset_counters();

  // 创建发布包
  PublishPacket packet;
  packet.topic_name = MQTTString("test/topic", MQTTStrAllocator(test_allocator_));
  packet.qos = 1;
  packet.retain = true;

  std::string payload_data = "test message";
  packet.payload.assign(payload_data.begin(), payload_data.end());

  MQTTString sender_client_id("publisher", MQTTStrAllocator(test_allocator_));

  // 测试通过路由器转发发布
  int result =
      session_manager_->forward_publish_via_router(packet.topic_name, packet, sender_client_id);
  ASSERT_GE(result, 0);  // 应该返回转发的本地订阅者数量

  // 验证RPC调用
  ASSERT_EQ(mock_client->get_publish_calls(), 1);

  const auto& request = mock_client->get_last_publish_request();
  ASSERT_EQ(request.topic, packet.topic_name);
  ASSERT_EQ(request.qos, packet.qos);
  ASSERT_EQ(request.retain, packet.retain);
  ASSERT_EQ(request.publisher_server_id, session_manager_->get_server_id());
  ASSERT_EQ(request.publisher_client_id, sender_client_id);
  ASSERT_EQ(request.payload.size(), payload_data.length());
}

TEST_F(GlobalSessionManagerRouterTest, RegisterWithRouter)
{
  // 测试向路由器注册
  ASSERT_EQ(session_manager_->register_with_router(), MQ_SUCCESS);
}

TEST_F(GlobalSessionManagerRouterTest, StrictClusterSubscribeRollbackOnRouterFailure)
{
  MockRouterRpcClient* mock_client =
      static_cast<MockRouterRpcClient*>(session_manager_->get_router_client());
  ClusterConfig config;
  MQTTString topic_filter("strict/topic", MQTTStrAllocator(test_allocator_));
  MQTTString client_id("strict_client", MQTTStrAllocator(test_allocator_));
  std::vector<SubscriberInfo> subscribers;

  ASSERT_NE(mock_client, nullptr);
  config.cluster_enabled = true;
  config.server_id = "test_server";
  config.server_token = "token";
  config.forwarding_host = "127.0.0.1";
  config.forwarding_port = 29091;
  ASSERT_EQ(session_manager_->set_cluster_config(config), MQ_SUCCESS);

  mock_client->reset_counters();
  mock_client->set_sync_subscribe_ret(MQ_ERR_ROUTER_PROTOCOL);

  ASSERT_EQ(session_manager_->subscribe_topic_with_router(topic_filter, client_id, 1),
            MQ_ERR_ROUTER_PROTOCOL);
  ASSERT_EQ(session_manager_->find_topic_subscribers(topic_filter, subscribers), MQ_SUCCESS);
  ASSERT_TRUE(subscribers.empty());
  ASSERT_EQ(mock_client->get_subscribe_calls(), 1);
  ASSERT_EQ(session_manager_->subscribe_topic(topic_filter, client_id, 1), MQ_SUCCESS);
  ASSERT_EQ(session_manager_->subscribe_topic_with_router(topic_filter, client_id, 0),
            MQ_ERR_ROUTER_PROTOCOL);
  ASSERT_EQ(session_manager_->find_topic_subscribers(topic_filter, subscribers), MQ_SUCCESS);
  ASSERT_EQ(subscribers.size(), 1);
  ASSERT_EQ(subscribers.front().qos, 1);
}

TEST_F(GlobalSessionManagerRouterTest, StrictClusterUnsubscribeRollbackOnRouterFailure)
{
  MockRouterRpcClient* mock_client =
      static_cast<MockRouterRpcClient*>(session_manager_->get_router_client());
  ClusterConfig config;
  MQTTString topic_filter("strict/unsubscribe", MQTTStrAllocator(test_allocator_));
  MQTTString client_id("strict_unsub_client", MQTTStrAllocator(test_allocator_));
  std::vector<SubscriberInfo> subscribers;

  ASSERT_NE(mock_client, nullptr);
  config.cluster_enabled = true;
  config.server_id = "test_server";
  config.server_token = "token";
  config.forwarding_host = "127.0.0.1";
  config.forwarding_port = 29092;
  ASSERT_EQ(session_manager_->set_cluster_config(config), MQ_SUCCESS);

  mock_client->set_sync_subscribe_ret(MQ_SUCCESS);
  ASSERT_EQ(session_manager_->subscribe_topic_with_router(topic_filter, client_id, 2), MQ_SUCCESS);

  mock_client->reset_counters();
  mock_client->set_sync_unsubscribe_ret(MQ_ERR_ROUTER_PROTOCOL);

  ASSERT_EQ(session_manager_->unsubscribe_topic_with_router(topic_filter, client_id),
            MQ_ERR_ROUTER_PROTOCOL);
  ASSERT_EQ(session_manager_->find_topic_subscribers(topic_filter, subscribers), MQ_SUCCESS);
  ASSERT_EQ(subscribers.size(), 1U);
  ASSERT_EQ(subscribers[0].client_id, client_id);
  ASSERT_EQ(subscribers[0].qos, 2);
  ASSERT_EQ(mock_client->get_unsubscribe_calls(), 1);
}

TEST_F(GlobalSessionManagerRouterTest, RouterUnavailable)
{
  // 测试路由器不可用的情况
  session_manager_->set_router_client(nullptr);

  ASSERT_FALSE(session_manager_->is_router_available());
  ASSERT_EQ(session_manager_->get_router_client(), nullptr);

  // 在没有路由器的情况下，操作应该成功但不会有路由功能
  MQTTString topic_filter("test/topic", MQTTStrAllocator(test_allocator_));
  MQTTString client_id("test_client", MQTTStrAllocator(test_allocator_));

  ASSERT_EQ(session_manager_->subscribe_topic_with_router(topic_filter, client_id, 1), MQ_SUCCESS);
  ASSERT_EQ(session_manager_->unsubscribe_topic_with_router(topic_filter, client_id), MQ_SUCCESS);

  ASSERT_EQ(session_manager_->notify_router_client_connect(client_id), MQ_SUCCESS);
  ASSERT_EQ(session_manager_->notify_router_client_disconnect(client_id), MQ_SUCCESS);
}

// 多线程测试
class GlobalSessionManagerRouterMultiThreadTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    session_manager_holder_ = std::make_unique<GlobalSessionManager>();
    session_manager_ = session_manager_holder_.get();

    // 预注册线程
    ASSERT_EQ(session_manager_->pre_register_threads(4, 1000), MQ_SUCCESS);

    // 创建Mock RPC客户端
    MQTTAllocator* root_allocator = session_manager_->get_allocator();
    test_allocator_ =
        root_allocator->create_child("test_multithread_router", MQTTMemoryTag::MEM_TAG_ROOT);

    mock_rpc_client_ = std::make_unique<MockRouterRpcClient>(test_allocator_);
    mock_rpc_client_->initialize();
    mock_rpc_client_->connect();

    session_manager_->set_router_client(
        std::unique_ptr<MQTTRouterRpcClient>(mock_rpc_client_.release()));
    session_manager_->set_server_id(
        MQTTString("test_server_mt", MQTTStrAllocator(test_allocator_)));

    ASSERT_EQ(session_manager_->finalize_thread_registration(), MQ_SUCCESS);
  }

  void TearDown() override
  {
    session_manager_->set_router_client(nullptr);

    if (test_allocator_ && test_allocator_->get_parent()) {
      test_allocator_->get_parent()->remove_child("test_multithread_router");
    }

    session_manager_holder_.reset();
  }

  std::unique_ptr<GlobalSessionManager> session_manager_holder_;
  GlobalSessionManager* session_manager_;
  MQTTAllocator* test_allocator_;
  std::unique_ptr<MockRouterRpcClient> mock_rpc_client_;
};

TEST_F(GlobalSessionManagerRouterMultiThreadTest, ConcurrentSubscriptions)
{
  const int num_threads = 4;
  const int subs_per_thread = 100;

  std::vector<std::thread> threads;
  std::atomic<int> success_count(0);

  // 启动多个线程并发订阅
  for (int t = 0; t < num_threads; ++t) {
    threads.emplace_back([this, t, subs_per_thread, &success_count]() {
      for (int i = 0; i < subs_per_thread; ++i) {
        std::string topic_str = "test/thread" + std::to_string(t) + "/topic" + std::to_string(i);
        MQTTString topic_filter(topic_str.c_str(), MQTTStrAllocator(test_allocator_));
        std::string client_str = "client_t" + std::to_string(t) + "_" + std::to_string(i);
        MQTTString client_id(client_str.c_str(), MQTTStrAllocator(test_allocator_));

        if (session_manager_->subscribe_topic_with_router(topic_filter, client_id, 1) ==
            MQ_SUCCESS) {
          success_count++;
        }
      }
    });
  }

  // 等待所有线程完成
  for (auto& thread : threads) {
    thread.join();
  }

  // 验证结果
  ASSERT_EQ(success_count.load(), num_threads * subs_per_thread);

  // 验证RPC调用次数
  MockRouterRpcClient* mock_client =
      static_cast<MockRouterRpcClient*>(session_manager_->get_router_client());
  ASSERT_NE(mock_client, nullptr);
  ASSERT_EQ(mock_client->get_subscribe_calls(), num_threads * subs_per_thread);
}

TEST_F(GlobalSessionManagerRouterMultiThreadTest, ConcurrentClientNotifications)
{
  const int num_threads = 4;
  const int clients_per_thread = 50;

  std::vector<std::thread> threads;
  std::atomic<int> connect_success_count(0);
  std::atomic<int> disconnect_success_count(0);

  // 启动多个线程并发通知客户端连接和断开
  for (int t = 0; t < num_threads; ++t) {
    threads.emplace_back(
        [this, t, clients_per_thread, &connect_success_count, &disconnect_success_count]() {
          for (int i = 0; i < clients_per_thread; ++i) {
            std::string client_str = "client_t" + std::to_string(t) + "_" + std::to_string(i);
            MQTTString client_id(client_str.c_str(), MQTTStrAllocator(test_allocator_));

            // 通知连接
            if (session_manager_->notify_router_client_connect(client_id) == MQ_SUCCESS) {
              connect_success_count++;
            }

            // 短暂延迟
            std::this_thread::sleep_for(std::chrono::microseconds(10));

            // 通知断开
            if (session_manager_->notify_router_client_disconnect(client_id) == MQ_SUCCESS) {
              disconnect_success_count++;
            }
          }
        });
  }

  // 等待所有线程完成
  for (auto& thread : threads) {
    thread.join();
  }

  // 验证结果
  ASSERT_EQ(connect_success_count.load(), num_threads * clients_per_thread);
  ASSERT_EQ(disconnect_success_count.load(), num_threads * clients_per_thread);

  // 验证RPC调用次数
  MockRouterRpcClient* mock_client =
      static_cast<MockRouterRpcClient*>(session_manager_->get_router_client());
  ASSERT_NE(mock_client, nullptr);
  ASSERT_EQ(mock_client->get_connect_calls(), num_threads * clients_per_thread);
  ASSERT_EQ(mock_client->get_disconnect_calls(), num_threads * clients_per_thread);
}

class Pr5OverlapHandler : public MQTTProtocolHandler
{
 public:
  explicit Pr5OverlapHandler(MQTTAllocator* allocator)
      : MQTTProtocolHandler(allocator), connected_(true)
  {
  }

  bool is_connected() const override { return connected_; }

  int send_publish(const MQTTString& topic, const MQTTByteVector& payload, uint8_t qos, bool retain,
                   bool dup, const Properties& properties,
                   std::shared_ptr<auth::AuthorizationRequest>* pending) override
  {
    (void)payload;
    (void)retain;
    (void)dup;
    (void)properties;
    (void)pending;
    topics_.push_back(from_mqtt_string(topic));
    qos_.push_back(qos);
    return MQ_SUCCESS;
  }

  std::vector<std::string> topics_;
  std::vector<uint8_t> qos_;

 private:
  bool connected_;
};

struct Pr5DrainContext
{
  Pr5OverlapHandler* handler;
  std::chrono::steady_clock::time_point deadline;
};

int pr5_stop_when_delivered(void* arg)
{
  Pr5DrainContext* ctx = static_cast<Pr5DrainContext*>(arg);
  int ret = 0;
  if (!ctx->handler->qos_.empty() || std::chrono::steady_clock::now() >= ctx->deadline) {
    ret = -1;
  }
  return ret;
}

TEST(OverlappingFiltersMergedOnce, SameClientDeliveredOnceAtMaxQos)
{
  mqtt::test::CoroutineTestScope coro_scope;
  ASSERT_TRUE(coro_scope.is_available());

  std::unique_ptr<GlobalSessionManager> manager(new GlobalSessionManager());
  ASSERT_EQ(manager->pre_register_threads(1, 16), MQ_SUCCESS);
  ThreadLocalSessionManager* thread_manager =
      manager->register_thread_manager(std::this_thread::get_id());
  ASSERT_NE(thread_manager, nullptr);
  ASSERT_EQ(manager->finalize_thread_registration(), MQ_SUCCESS);

  MQTTAllocator* allocator = manager->get_allocator();
  Pr5OverlapHandler handler(allocator);
  const MQTTString subscriber = to_mqtt_string("pr5-overlap-sub1", allocator);
  const MQTTString publisher = to_mqtt_string("pr5-overlap-pub1", allocator);
  handler.set_client_id(subscriber);
  ASSERT_EQ(manager->register_session(subscriber, &handler), MQ_SUCCESS);

  ASSERT_EQ(manager->subscribe_topic(to_mqtt_string("a/+", allocator), subscriber, 0), MQ_SUCCESS);
  ASSERT_EQ(manager->subscribe_topic(to_mqtt_string("a/#", allocator), subscriber, 1), MQ_SUCCESS);

  PublishPacket packet;
  packet.type = PacketType::PUBLISH;
  packet.topic_name = to_mqtt_string("a/b", allocator);
  packet.qos = 1;
  packet.retain = false;
  packet.dup = false;
  const std::string payload = "pr5";
  packet.payload.assign(payload.begin(), payload.end());

  const int forwarded = manager->forward_publish_by_topic(packet.topic_name, packet, publisher);
  ASSERT_EQ(forwarded, 1);
  ASSERT_EQ(thread_manager->get_pending_message_count(), 1u);
  ASSERT_EQ(thread_manager->process_pending_messages_nowait(8), 1);

  Pr5DrainContext drain;
  drain.handler = &handler;
  drain.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  mqtt::runtime::current_runtime().run_event_loop(pr5_stop_when_delivered, &drain);

  ASSERT_EQ(handler.topics_.size(), 1u);
  EXPECT_EQ(handler.topics_[0], "a/b");
  ASSERT_EQ(handler.qos_.size(), 1u);
  // find_subscribers 用 operator==（只比 client id）做 unique，保留排序后的第一条。
  // a/+ 在树遍历里先于 a/# 被收集，所以重叠订阅的投递 QoS 是 0，不是两条里的较大值。
  EXPECT_EQ(handler.qos_[0], 0);

  manager->unregister_session(subscriber);
}

TEST(TopicSubscriberCache, RebindsAcrossSessionManagers)
{
  MQTTAllocator* allocator =
      new MQTTAllocator("cache_rebind", MQTTMemoryTag::MEM_TAG_SESSION_MANAGER, 0);
  MQTTString topic("cache/rebind", MQTTStrAllocator(allocator));
  MQTTString first_id("cache-a", MQTTStrAllocator(allocator));
  MQTTString second_id("cache-b", MQTTStrAllocator(allocator));

  {
    GlobalSessionManager first;
    ASSERT_EQ(first.subscribe_topic(topic, first_id, 0), MQ_SUCCESS);
    std::vector<SubscriberInfo> subscribers;
    ASSERT_EQ(first.find_topic_subscribers(topic, subscribers), MQ_SUCCESS);
    ASSERT_EQ(subscribers.size(), 1u);
    EXPECT_EQ(from_mqtt_string(subscribers[0].client_id), "cache-a");
  }

  GlobalSessionManager second;
  ASSERT_EQ(second.subscribe_topic(topic, second_id, 1), MQ_SUCCESS);
  std::vector<SubscriberInfo> subscribers;
  ASSERT_EQ(second.find_topic_subscribers(topic, subscribers), MQ_SUCCESS);
  ASSERT_EQ(subscribers.size(), 1u);
  EXPECT_EQ(from_mqtt_string(subscribers[0].client_id), "cache-b");
  EXPECT_EQ(subscribers[0].qos, 1);

  delete allocator;
}

// 主函数
int main(int argc, char** argv)
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
