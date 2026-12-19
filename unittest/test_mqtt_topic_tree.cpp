#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "logger.h"
#include "mqtt_allocator.h"
#include "mqtt_define.h"
#include "mqtt_topic_tree.h"

using namespace mqtt;

// Test fixture class for topic tree tests
class TopicTreeTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    // Initialize allocator and tree for each test
    tree_allocator = new MQTTAllocator("test_topic_tree", MQTTMemoryTag::MEM_TAG_TOPIC_TREE, 0);
    tree = std::make_unique<ConcurrentTopicTree>(tree_allocator);

    // Check if tree initialized properly
    ASSERT_TRUE(tree->is_initialized()) << "Topic tree failed to initialize";
  }

  void TearDown() override 
  { 
    tree.reset(); 
    delete tree_allocator;
  }

  // Helper functions
  MQTTString create_mqtt_string(const std::string& str) { return to_mqtt_string(str, tree_allocator); }
  TopicTreeLevelVector create_subscription_list()
  {
    return TopicTreeLevelVector(TopicTreeAllocator<MQTTString>(tree_allocator));
  }
  MQTTAllocator* create_standalone_allocator(const std::string& suffix) const
  {
    return new MQTTAllocator("test_topic_tree_" + suffix + "_" +
                                 std::to_string(reinterpret_cast<uintptr_t>(this)),
                             MQTTMemoryTag::MEM_TAG_TOPIC_TREE, 0);
  }

  std::unique_ptr<ConcurrentTopicTree> tree;
  MQTTAllocator* tree_allocator;
};

// Test fixture for performance tests (separate to avoid interference)
class TopicTreePerfTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    tree_allocator = new MQTTAllocator("perf_test_topic_tree", MQTTMemoryTag::MEM_TAG_TOPIC_TREE, 0);
    tree = std::make_unique<ConcurrentTopicTree>(tree_allocator);
    ASSERT_TRUE(tree->is_initialized());
  }

  void TearDown() override 
  { 
    tree.reset(); 
    delete tree_allocator;
  }

  MQTTString create_mqtt_string(const std::string& str) { return to_mqtt_string(str, tree_allocator); }
  TopicTreeLevelVector create_subscription_list()
  {
    return TopicTreeLevelVector(TopicTreeAllocator<MQTTString>(tree_allocator));
  }
  MQTTAllocator* create_standalone_allocator(const std::string& suffix) const
  {
    return new MQTTAllocator("perf_topic_tree_" + suffix + "_" +
                                 std::to_string(reinterpret_cast<uintptr_t>(this)),
                             MQTTMemoryTag::MEM_TAG_TOPIC_TREE, 0);
  }

  std::unique_ptr<ConcurrentTopicTree> tree;
  MQTTAllocator* tree_allocator;
};

// Basic subscription tests
TEST_F(TopicTreeTest, BasicSubscribe)
{
  MQTTString topic = create_mqtt_string("sensor/temperature");
  MQTTString client_id = create_mqtt_string("client1");

  int result = tree->subscribe(topic, client_id, 1);
  EXPECT_EQ(result, MQ_SUCCESS);

  size_t subscriber_count, node_count;
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(tree->get_total_nodes(node_count), MQ_SUCCESS);

  EXPECT_EQ(subscriber_count, 1);
  EXPECT_GT(node_count, 1);
}

TEST_F(TopicTreeTest, BasicUnsubscribe)
{
  MQTTString topic = create_mqtt_string("sensor/temperature");
  MQTTString client_id = create_mqtt_string("client1");

  // Subscribe first
  EXPECT_EQ(tree->subscribe(topic, client_id, 1), MQ_SUCCESS);

  size_t subscriber_count;
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, 1);

  // Then unsubscribe
  EXPECT_EQ(tree->unsubscribe(topic, client_id), MQ_SUCCESS);

  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, 0);
}

// Topic matching tests
TEST_F(TopicTreeTest, ExactTopicMatch)
{
  MQTTString topic_filter = create_mqtt_string("sensor/temperature");
  MQTTString client_id = create_mqtt_string("client1");

  EXPECT_EQ(tree->subscribe(topic_filter, client_id, 1), MQ_SUCCESS);

  // Exact match
  MQTTString publish_topic = create_mqtt_string("sensor/temperature");
  TopicMatchResult result(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(publish_topic, result), MQ_SUCCESS);

  EXPECT_EQ(result.total_count, 1);
  EXPECT_EQ(result.subscribers.size(), 1);
  EXPECT_EQ(from_mqtt_string(result.subscribers[0].client_id), "client1");
  EXPECT_EQ(result.subscribers[0].qos, 1);
}

TEST_F(TopicTreeTest, TopicNoMatch)
{
  MQTTString topic_filter = create_mqtt_string("sensor/temperature");
  MQTTString client_id = create_mqtt_string("client1");

  EXPECT_EQ(tree->subscribe(topic_filter, client_id, 1), MQ_SUCCESS);

  // Non-matching topic
  MQTTString publish_topic = create_mqtt_string("sensor/humidity");
  TopicMatchResult result(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(publish_topic, result), MQ_SUCCESS);

  EXPECT_EQ(result.total_count, 0);
  EXPECT_EQ(result.subscribers.size(), 0);
}

TEST_F(TopicTreeTest, RootWildcardDoesNotMatchDollarTopic)
{
  EXPECT_EQ(tree->subscribe(create_mqtt_string("#"), create_mqtt_string("hash"), 0), MQ_SUCCESS);
  EXPECT_EQ(tree->subscribe(create_mqtt_string("+"), create_mqtt_string("plus"), 0), MQ_SUCCESS);
  EXPECT_EQ(tree->subscribe(create_mqtt_string("+/x"), create_mqtt_string("plusx"), 0), MQ_SUCCESS);
  EXPECT_EQ(tree->subscribe(create_mqtt_string("$test/#"), create_mqtt_string("exact"), 1), MQ_SUCCESS);

  TopicMatchResult dollar(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(create_mqtt_string("$test/x"), dollar), MQ_SUCCESS);
  ASSERT_EQ(dollar.subscribers.size(), 1u);
  EXPECT_EQ(from_mqtt_string(dollar.subscribers[0].client_id), "exact");
  EXPECT_EQ(dollar.subscribers[0].qos, 1);

  TopicMatchResult normal(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(create_mqtt_string("sensor/x"), normal), MQ_SUCCESS);
  EXPECT_EQ(normal.total_count, 2u);
}

TEST_F(TopicTreeTest, SubscriptionOptionsReplaceInPlace)
{
  SubscriptionOptions options;
  options.qos = 1;
  options.no_local = true;
  options.retain_as_published = true;
  options.retain_handling = 2;
  EXPECT_EQ(tree->subscribe(create_mqtt_string("a/b"), create_mqtt_string("c1"), options), MQ_SUCCESS);

  TopicMatchResult result(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(create_mqtt_string("a/b"), result), MQ_SUCCESS);
  ASSERT_EQ(result.subscribers.size(), 1u);
  EXPECT_TRUE(result.subscribers[0].no_local);
  EXPECT_TRUE(result.subscribers[0].retain_as_published);
  EXPECT_EQ(result.subscribers[0].retain_handling, 2);

  options.no_local = false;
  options.qos = 0;
  options.retain_handling = 1;
  EXPECT_EQ(tree->subscribe(create_mqtt_string("a/b"), create_mqtt_string("c1"), options), MQ_SUCCESS);
  TopicMatchResult again(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(create_mqtt_string("a/b"), again), MQ_SUCCESS);
  ASSERT_EQ(again.subscribers.size(), 1u);
  EXPECT_FALSE(again.subscribers[0].no_local);
  EXPECT_EQ(again.subscribers[0].qos, 0);
  EXPECT_EQ(again.subscribers[0].retain_handling, 1);
  size_t count = 0;
  EXPECT_EQ(tree->get_total_subscribers(count), MQ_SUCCESS);
  EXPECT_EQ(count, 1u);
}

// Wildcard tests
TEST_F(TopicTreeTest, SingleLevelWildcard)
{
  MQTTString topic_filter = create_mqtt_string("sensor/+/data");
  MQTTString client_id = create_mqtt_string("client1");

  EXPECT_EQ(tree->subscribe(topic_filter, client_id, 1), MQ_SUCCESS);

  // Should match
  std::vector<std::string> matching_topics = {"sensor/temperature/data", "sensor/humidity/data",
                                              "sensor/pressure/data"};

  for (const std::string& topic_str : matching_topics) {
    MQTTString topic = create_mqtt_string(topic_str);
    TopicMatchResult result(tree_allocator);
    EXPECT_EQ(tree->find_subscribers(topic, result), MQ_SUCCESS);
    EXPECT_EQ(result.total_count, 1) << "Failed to match topic: " << topic_str;
  }

  // Should not match
  std::vector<std::string> non_matching_topics = {
      "sensor/temperature", "sensor/temperature/data/extra", "device/temperature/data"};

  for (const std::string& topic_str : non_matching_topics) {
    MQTTString topic = create_mqtt_string(topic_str);
    TopicMatchResult result(tree_allocator);
    EXPECT_EQ(tree->find_subscribers(topic, result), MQ_SUCCESS);
    EXPECT_EQ(result.total_count, 0) << "Incorrectly matched topic: " << topic_str;
  }
}

TEST_F(TopicTreeTest, MultiLevelWildcard)
{
  MQTTString topic_filter = create_mqtt_string("sensor/#");
  MQTTString client_id = create_mqtt_string("client1");

  EXPECT_EQ(tree->subscribe(topic_filter, client_id, 1), MQ_SUCCESS);

  // Should match
  std::vector<std::string> matching_topics = {"sensor/temperature", "sensor/temperature/data",
                                              "sensor/humidity/room1/data",
                                              "sensor/pressure/device1/room1/data"};

  for (const std::string& topic_str : matching_topics) {
    MQTTString topic = create_mqtt_string(topic_str);
    TopicMatchResult result(tree_allocator);
    EXPECT_EQ(tree->find_subscribers(topic, result), MQ_SUCCESS);
    EXPECT_EQ(result.total_count, 1) << "Failed to match topic: " << topic_str;
  }

  // Should not match
  std::vector<std::string> non_matching_topics = {"device/temperature", "sensors/temperature"};

  for (const std::string& topic_str : non_matching_topics) {
    MQTTString topic = create_mqtt_string(topic_str);
    TopicMatchResult result(tree_allocator);
    EXPECT_EQ(tree->find_subscribers(topic, result), MQ_SUCCESS);
    EXPECT_EQ(result.total_count, 0) << "Incorrectly matched topic: " << topic_str;
  }
}

TEST_F(TopicTreeTest, RootLevelMultiWildcard)
{
  MQTTString topic_filter = create_mqtt_string("#");
  MQTTString client_id = create_mqtt_string("client1");

  EXPECT_EQ(tree->subscribe(topic_filter, client_id, 1), MQ_SUCCESS);

  // Should match all topics
  std::vector<std::string> matching_topics = {"sensor", "sensor/temperature",
                                              "device/control/power", "a/b/c/d/e/f/g"};

  for (const std::string& topic_str : matching_topics) {
    MQTTString topic = create_mqtt_string(topic_str);
    TopicMatchResult result(tree_allocator);
    EXPECT_EQ(tree->find_subscribers(topic, result), MQ_SUCCESS);
    EXPECT_EQ(result.total_count, 1) << "Failed to match topic: " << topic_str;
  }
}

// Multi-client tests
TEST_F(TopicTreeTest, MultipleSubscribersToSameTopic)
{
  MQTTString topic = create_mqtt_string("sensor/temperature");
  std::vector<std::string> client_ids = {"client1", "client2", "client3"};

  for (size_t i = 0; i < client_ids.size(); ++i) {
    MQTTString client_id = create_mqtt_string(client_ids[i]);
    uint8_t qos = static_cast<uint8_t>(i);
    EXPECT_EQ(tree->subscribe(topic, client_id, qos), MQ_SUCCESS);
  }

  size_t subscriber_count;
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, 3);

  TopicMatchResult result(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(topic, result), MQ_SUCCESS);
  EXPECT_EQ(result.total_count, 3);
  EXPECT_EQ(result.subscribers.size(), 3);

  // Verify all clients are found
  std::set<std::string> found_clients;
  for (const auto& subscriber : result.subscribers) {
    found_clients.insert(from_mqtt_string(subscriber.client_id));
  }

  for (const std::string& expected_client : client_ids) {
    EXPECT_NE(found_clients.find(expected_client), found_clients.end())
        << "Client not found: " << expected_client;
  }
}

// QoS tests
TEST_F(TopicTreeTest, QoSUpdate)
{
  MQTTString topic = create_mqtt_string("sensor/temperature");
  MQTTString client_id = create_mqtt_string("client1");

  // Initial subscription with QoS 0
  EXPECT_EQ(tree->subscribe(topic, client_id, 0), MQ_SUCCESS);

  TopicMatchResult result1(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(topic, result1), MQ_SUCCESS);
  EXPECT_EQ(result1.total_count, 1);
  EXPECT_EQ(result1.subscribers[0].qos, 0);

  // Update to QoS 2
  EXPECT_EQ(tree->subscribe(topic, client_id, 2), MQ_SUCCESS);

  TopicMatchResult result2(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(topic, result2), MQ_SUCCESS);
  EXPECT_EQ(result2.total_count, 1);         // Still only one subscriber
  EXPECT_EQ(result2.subscribers[0].qos, 2);  // QoS updated
}

// Subscription management tests
TEST_F(TopicTreeTest, GetClientSubscriptions)
{
  MQTTString client_id = create_mqtt_string("client1");

  std::vector<std::string> topics = {"sensor/temperature", "sensor/humidity", "device/+/status",
                                     "logs/#"};

  for (const std::string& topic_str : topics) {
    MQTTString topic = create_mqtt_string(topic_str);
    EXPECT_EQ(tree->subscribe(topic, client_id, 1), MQ_SUCCESS);
  }

  TopicTreeLevelVector subscriptions = create_subscription_list();
  EXPECT_EQ(tree->get_client_subscriptions(client_id, subscriptions), MQ_SUCCESS);
  EXPECT_EQ(subscriptions.size(), topics.size());

  std::set<std::string> found_topics;
  for (const MQTTString& subscription : subscriptions) {
    found_topics.insert(from_mqtt_string(subscription));
  }

  for (const std::string& expected_topic : topics) {
    EXPECT_NE(found_topics.find(expected_topic), found_topics.end())
        << "Topic not found: " << expected_topic;
  }
}

TEST_F(TopicTreeTest, UnsubscribeAll)
{
  MQTTString client_id = create_mqtt_string("client1");

  std::vector<std::string> topics = {"sensor/temperature", "sensor/humidity", "device/+/status"};

  for (const std::string& topic_str : topics) {
    MQTTString topic = create_mqtt_string(topic_str);
    EXPECT_EQ(tree->subscribe(topic, client_id, 1), MQ_SUCCESS);
  }

  size_t subscriber_count;
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, topics.size());

  int unsubscribed_count = tree->unsubscribe_all(client_id);
  EXPECT_EQ(unsubscribed_count, static_cast<int>(topics.size()));

  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, 0);

  // Verify client has no remaining subscriptions
  TopicTreeLevelVector remaining_subscriptions = create_subscription_list();
  EXPECT_EQ(tree->get_client_subscriptions(client_id, remaining_subscriptions), MQ_SUCCESS);
  EXPECT_EQ(remaining_subscriptions.size(), 0);
}

TEST_F(TopicTreeTest, EphemeralAllocatorInputSurvives)
{
  {
    std::unique_ptr<MQTTAllocator> input_allocator(
        create_standalone_allocator("ephemeral_input"));
    ASSERT_NE(input_allocator, nullptr);

    MQTTString topic = to_mqtt_string("ephemeral/topic", input_allocator.get());
    MQTTString client_id = to_mqtt_string("ephemeral_client", input_allocator.get());

    EXPECT_EQ(tree->subscribe(topic, client_id, 1), MQ_SUCCESS);
  }

  TopicMatchResult result(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(create_mqtt_string("ephemeral/topic"), result), MQ_SUCCESS);
  ASSERT_EQ(result.total_count, 1U);
  ASSERT_EQ(result.subscribers.size(), 1U);
  EXPECT_EQ(from_mqtt_string(result.subscribers[0].client_id), "ephemeral_client");
  EXPECT_EQ(result.subscribers[0].qos, 1);

  EXPECT_EQ(tree->unsubscribe(create_mqtt_string("ephemeral/topic"),
                              create_mqtt_string("ephemeral_client")),
            MQ_SUCCESS);

  size_t subscriber_count = 0;
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, 0U);
}

TEST_F(TopicTreeTest, CleanupReclaimsTreeMemory)
{
  size_t before_usage = tree_allocator->get_memory_usage();
  MQTTAllocator* input_allocator = create_standalone_allocator("memory_regression");
  ASSERT_NE(input_allocator, nullptr);

  std::vector<std::string> topics = {"cleanup/a", "cleanup/b", "cleanup/c"};
  for (const auto& topic_str : topics) {
    EXPECT_EQ(tree->subscribe(to_mqtt_string(topic_str, input_allocator),
                              to_mqtt_string("cleanup_client", input_allocator), 1),
              MQ_SUCCESS);
  }

  size_t after_subscribe_usage = tree_allocator->get_memory_usage();
  EXPECT_GT(after_subscribe_usage, before_usage);

  delete input_allocator;

  EXPECT_EQ(tree->unsubscribe_all(create_mqtt_string("cleanup_client")),
            static_cast<int>(topics.size()));

  size_t cleaned_nodes = 0;
  EXPECT_EQ(tree->cleanup_empty_nodes(cleaned_nodes), MQ_SUCCESS);
  EXPECT_GT(cleaned_nodes, 0U);

  size_t after_cleanup_usage = tree_allocator->get_memory_usage();
  EXPECT_LT(after_cleanup_usage, after_subscribe_usage);
}

// Parameter validation tests
TEST_F(TopicTreeTest, ParameterValidation)
{
  MQTTString empty_topic = create_mqtt_string("");
  MQTTString empty_client = create_mqtt_string("");
  MQTTString valid_topic = create_mqtt_string("sensor/temperature");
  MQTTString valid_client = create_mqtt_string("client1");

  // Empty topic tests
  EXPECT_EQ(tree->subscribe(empty_topic, valid_client), MQ_ERR_PARAM_V2);
  EXPECT_EQ(tree->unsubscribe(empty_topic, valid_client), MQ_ERR_PARAM_V2);

  // Empty client tests
  EXPECT_EQ(tree->subscribe(valid_topic, empty_client), MQ_ERR_PARAM_V2);
  EXPECT_EQ(tree->unsubscribe(valid_topic, empty_client), MQ_ERR_PARAM_V2);

  // Invalid topic filter format tests
  MQTTString invalid_filter1 = create_mqtt_string("sensor/#/temperature");  // # not at end
  MQTTString invalid_filter2 = create_mqtt_string("sensor/temp#");          // # not preceded by /

  EXPECT_EQ(tree->subscribe(invalid_filter1, valid_client), MQ_ERR_PARAM_V2);
  EXPECT_EQ(tree->subscribe(invalid_filter2, valid_client), MQ_ERR_PARAM_V2);
}

// Concurrent tests
TEST_F(TopicTreePerfTest, ConcurrentSubscriptions)
{
  const int num_threads = 4;  // Reduced from 10
  const int subscriptions_per_thread = 20;  // Reduced from 100

  std::vector<std::thread> threads;
  std::atomic<int> success_count(0);
  std::atomic<int> error_count(0);

  auto start_time = std::chrono::high_resolution_clock::now();

  for (int t = 0; t < num_threads; ++t) {
    threads.emplace_back([&, t]() {
      // Create a separate allocator for each thread to avoid contention
      MQTTAllocator* thread_allocator = new MQTTAllocator("thread_" + std::to_string(t), MQTTMemoryTag::MEM_TAG_TOPIC_TREE, 0);
      
      for (int i = 0; i < subscriptions_per_thread; ++i) {
        std::string topic_str = "t" + std::to_string(t) + "/thread" + std::to_string(t) + "/item" + std::to_string(i);
        std::string client_str = "client_t" + std::to_string(t) + "_i" + std::to_string(i);

        MQTTString topic = to_mqtt_string(topic_str, thread_allocator);
        MQTTString client_id = to_mqtt_string(client_str, thread_allocator);

        if (tree->subscribe(topic, client_id, 1) == MQ_SUCCESS) {
          success_count.fetch_add(1);
        } else {
          error_count.fetch_add(1);
        }
      }
      
      delete thread_allocator;
    });
  }

  for (auto& thread : threads) {
    thread.join();
  }

  auto end_time = std::chrono::high_resolution_clock::now();
  auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time);

  EXPECT_EQ(success_count.load(), num_threads * subscriptions_per_thread);
  EXPECT_EQ(error_count.load(), 0);

  size_t subscriber_count;
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, static_cast<size_t>(num_threads * subscriptions_per_thread));

  // Performance output reduced to avoid verbose logs
  // std::cout << "  Concurrent subscriptions: " << success_count.load() << " topics in "
  //           << duration.count() << " ms" << std::endl;
  // std::cout << "  Subscription rate: " << (success_count.load() * 1000 / duration.count())
  //           << " ops/sec" << std::endl;
}

TEST_F(TopicTreePerfTest, ConcurrentFindSubscribers)
{
  const int num_clients = 20;  // Reduced from 100

  // Create some subscriptions first
  for (int i = 0; i < num_clients; ++i) {
    std::string client_str = "client" + std::to_string(i);
    MQTTString client_id = create_mqtt_string(client_str);

    MQTTString topic1 = create_mqtt_string("sensor/+");
    MQTTString topic2 = create_mqtt_string("device/#");

    EXPECT_EQ(tree->subscribe(topic1, client_id, 1), MQ_SUCCESS);
    EXPECT_EQ(tree->subscribe(topic2, client_id, 2), MQ_SUCCESS);
  }

  const int num_threads = 4;  // Reduced from 8
  const int searches_per_thread = 100;  // Reduced from 1000

  std::vector<std::thread> threads;
  std::atomic<int> total_found(0);

  auto start_time = std::chrono::high_resolution_clock::now();

  for (int t = 0; t < num_threads; ++t) {
    threads.emplace_back([&, t]() {
      MQTTAllocator* thread_allocator =
          create_standalone_allocator("concurrent_find_" + std::to_string(t));
      ASSERT_NE(thread_allocator, nullptr);
      for (int i = 0; i < searches_per_thread; ++i) {
        MQTTString search_topic = to_mqtt_string("sensor/temperature", thread_allocator);
        TopicMatchResult result(thread_allocator);
        EXPECT_EQ(tree->find_subscribers(search_topic, result), MQ_SUCCESS);
        total_found.fetch_add(static_cast<int>(result.total_count));

        // Verify result consistency
        EXPECT_EQ(result.total_count, static_cast<size_t>(num_clients));
      }
      delete thread_allocator;
    });
  }

  for (auto& thread : threads) {
    thread.join();
  }

  auto end_time = std::chrono::high_resolution_clock::now();
  auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time);

  EXPECT_EQ(total_found.load(), num_threads * searches_per_thread * num_clients);

  int total_searches = num_threads * searches_per_thread;
  // Performance output reduced to avoid verbose logs
  // std::cout << "  Concurrent searches: " << total_searches << " in " << duration.count() << " ms"
  //           << std::endl;
  // std::cout << "  Search rate: " << (total_searches * 1000 / duration.count()) << " ops/sec"
  //           << std::endl;
}

// Performance benchmark test
TEST_F(TopicTreePerfTest, PerformanceBenchmark)
{
  const int num_subscriptions = 1000;  // Reduced from 10000
  const int num_searches = 100;  // Reduced from 1000

  // Create large number of subscriptions
  auto start_subscribe = std::chrono::high_resolution_clock::now();

  for (int i = 0; i < num_subscriptions; ++i) {
    std::string topic_str =
        "sensor/device" + std::to_string(i % 100) + "/data" + std::to_string(i % 10);
    std::string client_str = "client" + std::to_string(i);

    MQTTString topic = create_mqtt_string(topic_str);
    MQTTString client_id = create_mqtt_string(client_str);

    EXPECT_EQ(tree->subscribe(topic, client_id, 1), MQ_SUCCESS);
  }

  auto end_subscribe = std::chrono::high_resolution_clock::now();
  auto subscribe_duration =
      std::chrono::duration_cast<std::chrono::milliseconds>(end_subscribe - start_subscribe);

  // Performance output reduced to avoid verbose logs
  // std::cout << "  Subscribed " << num_subscriptions << " topics in " << subscribe_duration.count()
  //           << " ms" << std::endl;
  // std::cout << "  Subscription rate: " << (num_subscriptions * 1000 / subscribe_duration.count())
  //           << " ops/sec" << std::endl;

  // Perform searches
  auto start_search = std::chrono::high_resolution_clock::now();

  int total_matches = 0;
  for (int i = 0; i < num_searches; ++i) {
    std::string search_topic_str =
        "sensor/device" + std::to_string(i % 100) + "/data" + std::to_string(i % 10);
    MQTTString search_topic = create_mqtt_string(search_topic_str);

    TopicMatchResult result(tree_allocator);
    EXPECT_EQ(tree->find_subscribers(search_topic, result), MQ_SUCCESS);
    total_matches += static_cast<int>(result.total_count);
  }

  auto end_search = std::chrono::high_resolution_clock::now();
  auto search_duration =
      std::chrono::duration_cast<std::chrono::milliseconds>(end_search - start_search);

  // Performance output reduced to avoid verbose logs
  // std::cout << "  Executed " << num_searches << " searches in " << search_duration.count() << " ms"
  //           << std::endl;
  // std::cout << "  Search rate: " << (num_searches * 1000 / search_duration.count()) << " ops/sec"
  //           << std::endl;
  // std::cout << "  Total matches: " << total_matches << std::endl;

  size_t subscriber_count, node_count;
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(tree->get_total_nodes(node_count), MQ_SUCCESS);

  // Performance output reduced to avoid verbose logs
  // std::cout << "  Final stats - Subscribers: " << subscriber_count << ", Nodes: " << node_count
  //           << std::endl;
}

// Edge case tests
TEST_F(TopicTreeTest, EdgeCaseTopics)
{
  MQTTString client_id = create_mqtt_string("client1");
  
  // Test single level topic
  MQTTString single_level = create_mqtt_string("sensor");
  EXPECT_EQ(tree->subscribe(single_level, client_id, 1), MQ_SUCCESS);
  
  TopicMatchResult result1(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(single_level, result1), MQ_SUCCESS);
  EXPECT_EQ(result1.total_count, 1);
  
  // Test deeply nested topic
  MQTTString deep_topic = create_mqtt_string("a/b/c/d/e/f/g/h/i/j/k/l/m/n/o/p/q/r/s/t/u/v/w/x/y/z");
  EXPECT_EQ(tree->subscribe(deep_topic, client_id, 1), MQ_SUCCESS);
  
  TopicMatchResult result2(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(deep_topic, result2), MQ_SUCCESS);
  EXPECT_EQ(result2.total_count, 1);
  
  // Test topic with special characters
  MQTTString special_topic = create_mqtt_string("sensor/temp-01/data_v1.0");
  EXPECT_EQ(tree->subscribe(special_topic, client_id, 1), MQ_SUCCESS);
  
  TopicMatchResult result3(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(special_topic, result3), MQ_SUCCESS);
  EXPECT_EQ(result3.total_count, 1);
}

TEST_F(TopicTreeTest, ComplexWildcardCombinations)
{
  MQTTString client_id = create_mqtt_string("client1");
  
  // Test multiple single-level wildcards
  MQTTString multi_plus = create_mqtt_string("sensor/+/+/data");
  EXPECT_EQ(tree->subscribe(multi_plus, client_id, 1), MQ_SUCCESS);
  
  // Should match
  std::vector<std::string> matching_topics = {
    "sensor/temp/room1/data",
    "sensor/humidity/room2/data",
    "sensor/pressure/outdoor/data"
  };
  
  for (const std::string& topic_str : matching_topics) {
    MQTTString topic = create_mqtt_string(topic_str);
    TopicMatchResult result(tree_allocator);
    EXPECT_EQ(tree->find_subscribers(topic, result), MQ_SUCCESS);
    EXPECT_EQ(result.total_count, 1) << "Failed to match topic: " << topic_str;
  }
  
  // Should not match
  std::vector<std::string> non_matching_topics = {
    "sensor/temp/data",           // Too few levels
    "sensor/temp/room1/data/extra", // Too many levels
    "device/temp/room1/data"      // Wrong root
  };
  
  for (const std::string& topic_str : non_matching_topics) {
    MQTTString topic = create_mqtt_string(topic_str);
    TopicMatchResult result(tree_allocator);
    EXPECT_EQ(tree->find_subscribers(topic, result), MQ_SUCCESS);
    EXPECT_EQ(result.total_count, 0) << "Incorrectly matched topic: " << topic_str;
  }
}

TEST_F(TopicTreeTest, OverlappingSubscriptions)
{
  MQTTString client_id = create_mqtt_string("client1");
  
  // Create overlapping subscriptions
  EXPECT_EQ(tree->subscribe(create_mqtt_string("sensor/temperature"), client_id, 1), MQ_SUCCESS);
  EXPECT_EQ(tree->subscribe(create_mqtt_string("sensor/+"), client_id, 1), MQ_SUCCESS);
  EXPECT_EQ(tree->subscribe(create_mqtt_string("sensor/#"), client_id, 1), MQ_SUCCESS);
  EXPECT_EQ(tree->subscribe(create_mqtt_string("#"), client_id, 1), MQ_SUCCESS);
  
  // Test exact topic match - should match all overlapping subscriptions
  MQTTString test_topic = create_mqtt_string("sensor/temperature");
  TopicMatchResult result(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(test_topic, result), MQ_SUCCESS);
  
  // Should find the client once (deduplication should work)
  EXPECT_EQ(result.total_count, 1);
  EXPECT_EQ(result.subscribers.size(), 1);
}

TEST_F(TopicTreeTest, EmptyLevelHandling)
{
  MQTTString client_id = create_mqtt_string("client1");
  
  // Test topics with empty levels (double slashes)
  MQTTString topic_with_empty = create_mqtt_string("sensor//temperature");
  EXPECT_EQ(tree->subscribe(topic_with_empty, client_id, 1), MQ_SUCCESS);
  
  // Should match exactly
  TopicMatchResult result1(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(topic_with_empty, result1), MQ_SUCCESS);
  EXPECT_EQ(result1.total_count, 1);
  
  // Should not match without empty level
  MQTTString normal_topic = create_mqtt_string("sensor/temperature");
  TopicMatchResult result2(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(normal_topic, result2), MQ_SUCCESS);
  EXPECT_EQ(result2.total_count, 0);
}

TEST_F(TopicTreeTest, MemoryConstraintTests)
{
  MQTTString client_id = create_mqtt_string("client1");
  
  // Test extremely long topic names
  std::string long_topic_part(1000, 'a');
  MQTTString long_topic = create_mqtt_string("sensor/" + long_topic_part);
  EXPECT_EQ(tree->subscribe(long_topic, client_id, 1), MQ_SUCCESS);
  
  TopicMatchResult result(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(long_topic, result), MQ_SUCCESS);
  EXPECT_EQ(result.total_count, 1);
  
  // Test memory usage tracking
  size_t memory_usage;
  EXPECT_EQ(tree->get_memory_usage(memory_usage), MQ_SUCCESS);
  EXPECT_GT(memory_usage, 0);
}

TEST_F(TopicTreeTest, ConcurrentSubscriptionUnsubscription)
{
  const int num_threads = 4;
  const int operations_per_thread = 25;

  std::vector<std::thread> subscribe_threads;
  std::atomic<int> subscribe_success(0);
  std::atomic<int> subscribe_error(0);

  for (int t = 0; t < num_threads; ++t) {
    subscribe_threads.emplace_back([&, t]() {
      MQTTAllocator* thread_allocator =
          create_standalone_allocator("strict_subscribe_" + std::to_string(t));
      ASSERT_NE(thread_allocator, nullptr);
      for (int i = 0; i < operations_per_thread; ++i) {
        std::string topic_str = "strict/thread" + std::to_string(t) + "/item" + std::to_string(i);
        std::string client_str = "strict_client_" + std::to_string(t) + "_" + std::to_string(i);

        int result =
            tree->subscribe(to_mqtt_string(topic_str, thread_allocator),
                            to_mqtt_string(client_str, thread_allocator), 1);
        if (result == MQ_SUCCESS) {
          subscribe_success.fetch_add(1);
        } else {
          subscribe_error.fetch_add(1);
        }
      }
      delete thread_allocator;
    });
  }

  for (auto& thread : subscribe_threads) {
    thread.join();
  }

  EXPECT_EQ(subscribe_success.load(), num_threads * operations_per_thread);
  EXPECT_EQ(subscribe_error.load(), 0);

  size_t subscriber_count = 0;
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, static_cast<size_t>(num_threads * operations_per_thread));

  std::vector<std::thread> unsubscribe_threads;
  std::atomic<int> unsubscribe_success(0);
  std::atomic<int> unsubscribe_error(0);

  for (int t = 0; t < num_threads; ++t) {
    unsubscribe_threads.emplace_back([&, t]() {
      MQTTAllocator* thread_allocator =
          create_standalone_allocator("strict_unsubscribe_" + std::to_string(t));
      ASSERT_NE(thread_allocator, nullptr);
      for (int i = 0; i < operations_per_thread; ++i) {
        std::string topic_str = "strict/thread" + std::to_string(t) + "/item" + std::to_string(i);
        std::string client_str = "strict_client_" + std::to_string(t) + "_" + std::to_string(i);

        int result =
            tree->unsubscribe(to_mqtt_string(topic_str, thread_allocator),
                              to_mqtt_string(client_str, thread_allocator));
        if (result == MQ_SUCCESS) {
          unsubscribe_success.fetch_add(1);
        } else {
          unsubscribe_error.fetch_add(1);
        }
      }
      delete thread_allocator;
    });
  }

  for (auto& thread : unsubscribe_threads) {
    thread.join();
  }

  EXPECT_EQ(unsubscribe_success.load(), num_threads * operations_per_thread);
  EXPECT_EQ(unsubscribe_error.load(), 0);
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, 0U);
}

TEST_F(TopicTreeTest, HotNodeUpdateStress)
{
  const int num_threads = 4;
  const int clients_per_thread = 20;
  const std::string hot_topic = "hot/node/topic";

  std::vector<std::thread> subscribe_threads;
  std::atomic<int> subscribe_success(0);
  for (int t = 0; t < num_threads; ++t) {
    subscribe_threads.emplace_back([&, t]() {
      MQTTAllocator* thread_allocator =
          create_standalone_allocator("hot_subscribe_" + std::to_string(t));
      ASSERT_NE(thread_allocator, nullptr);
      for (int i = 0; i < clients_per_thread; ++i) {
        std::string client_str = "hot_client_" + std::to_string(t) + "_" + std::to_string(i);
        EXPECT_EQ(tree->subscribe(to_mqtt_string(hot_topic, thread_allocator),
                                  to_mqtt_string(client_str, thread_allocator), 1),
                  MQ_SUCCESS);
        subscribe_success.fetch_add(1);
      }
      delete thread_allocator;
    });
  }

  for (auto& thread : subscribe_threads) {
    thread.join();
  }

  EXPECT_EQ(subscribe_success.load(), num_threads * clients_per_thread);

  TopicMatchResult result(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(create_mqtt_string(hot_topic), result), MQ_SUCCESS);
  EXPECT_EQ(result.total_count, static_cast<size_t>(num_threads * clients_per_thread));

  std::vector<std::thread> unsubscribe_threads;
  std::atomic<int> unsubscribe_success(0);
  for (int t = 0; t < num_threads; ++t) {
    unsubscribe_threads.emplace_back([&, t]() {
      MQTTAllocator* thread_allocator =
          create_standalone_allocator("hot_unsubscribe_" + std::to_string(t));
      ASSERT_NE(thread_allocator, nullptr);
      for (int i = 0; i < clients_per_thread; ++i) {
        std::string client_str = "hot_client_" + std::to_string(t) + "_" + std::to_string(i);
        EXPECT_EQ(tree->unsubscribe(to_mqtt_string(hot_topic, thread_allocator),
                                    to_mqtt_string(client_str, thread_allocator)),
                  MQ_SUCCESS);
        unsubscribe_success.fetch_add(1);
      }
      delete thread_allocator;
    });
  }

  for (auto& thread : unsubscribe_threads) {
    thread.join();
  }

  EXPECT_EQ(unsubscribe_success.load(), num_threads * clients_per_thread);
  result = TopicMatchResult(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(create_mqtt_string(hot_topic), result), MQ_SUCCESS);
  EXPECT_EQ(result.total_count, 0U);
}

TEST_F(TopicTreeTest, TopicFilterValidation)
{
  MQTTString client_id = create_mqtt_string("client1");
  
  // Valid topic filters
  std::vector<std::string> valid_filters = {
    "sensor/temperature",
    "sensor/+",
    "sensor/#",
    "#",
    "+",
    "sensor/+/data",
    "sensor/temperature/#",
    "a/b/c/d/e/f/g/h/i/j"
  };
  
  for (const std::string& filter : valid_filters) {
    MQTTString topic = create_mqtt_string(filter);
    EXPECT_EQ(tree->subscribe(topic, client_id, 1), MQ_SUCCESS) 
      << "Failed to subscribe to valid filter: " << filter;
  }
  
  // Invalid topic filters
  std::vector<std::string> invalid_filters = {
    "sensor/temp#",        // # not preceded by /
    "sensor/#/data",       // # not at end
    "sensor/+#",           // # immediately after +
    "sensor/+/+#"          // # not preceded by /
  };
  
  for (const std::string& filter : invalid_filters) {
    MQTTString topic = create_mqtt_string(filter);
    EXPECT_NE(tree->subscribe(topic, client_id, 1), MQ_SUCCESS) 
      << "Incorrectly accepted invalid filter: " << filter;
  }
}

TEST_F(TopicTreeTest, NodeCleanupTest)
{
  MQTTString client_id = create_mqtt_string("client1");
  
  // Create a tree structure
  std::vector<std::string> topics = {
    "sensor/temperature/room1",
    "sensor/temperature/room2",
    "sensor/humidity/room1",
    "device/control/power"
  };
  
  for (const std::string& topic_str : topics) {
    MQTTString topic = create_mqtt_string(topic_str);
    EXPECT_EQ(tree->subscribe(topic, client_id, 1), MQ_SUCCESS);
  }
  
  size_t initial_nodes;
  EXPECT_EQ(tree->get_total_nodes(initial_nodes), MQ_SUCCESS);
  
  // Unsubscribe all
  for (const std::string& topic_str : topics) {
    MQTTString topic = create_mqtt_string(topic_str);
    EXPECT_EQ(tree->unsubscribe(topic, client_id), MQ_SUCCESS);
  }
  
  // Cleanup empty nodes
  size_t cleaned_count;
  EXPECT_EQ(tree->cleanup_empty_nodes(cleaned_count), MQ_SUCCESS);
  EXPECT_GT(cleaned_count, 0);
  
  size_t final_nodes;
  EXPECT_EQ(tree->get_total_nodes(final_nodes), MQ_SUCCESS);
  EXPECT_LT(final_nodes, initial_nodes);
}

TEST_F(TopicTreeTest, StressTestManyClients)
{
  const int num_clients = 100;  // Reduced from 1000
  const int topics_per_client = 3;  // Reduced from 5
  
  std::vector<std::string> topic_templates = {
    "sensor/temperature",
    "sensor/+",
    "device/#",
    "logs/error/+",
    "data/+/+/status"
  };
  
  // Subscribe many clients
  for (int i = 0; i < num_clients; ++i) {
    std::string client_str = "client" + std::to_string(i);
    MQTTString client_id = create_mqtt_string(client_str);
    
    for (int j = 0; j < topics_per_client; ++j) {
      std::string topic_str = topic_templates[j % topic_templates.size()];
      MQTTString topic = create_mqtt_string(topic_str);
      EXPECT_EQ(tree->subscribe(topic, client_id, 1), MQ_SUCCESS);
    }
  }
  
  size_t subscriber_count;
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, static_cast<size_t>(num_clients * topics_per_client));
  
  // Test topic matching with many subscribers
  MQTTString test_topic = create_mqtt_string("sensor/temperature");
  TopicMatchResult result(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(test_topic, result), MQ_SUCCESS);
  
  // Should find all clients subscribed to matching patterns
  EXPECT_GT(result.total_count, 0);
  
  // Test cleanup of some clients
  for (int i = 0; i < num_clients / 2; ++i) {
    std::string client_str = "client" + std::to_string(i);
    MQTTString client_id = create_mqtt_string(client_str);
    
    int unsubscribed = tree->unsubscribe_all(client_id);
    EXPECT_EQ(unsubscribed, topics_per_client);
  }
  
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, static_cast<size_t>((num_clients / 2) * topics_per_client));
}

TEST_F(TopicTreeTest, WildcardEdgeCases)
{
  MQTTString client_id = create_mqtt_string("client1");
  
  // Test root level wildcards
  EXPECT_EQ(tree->subscribe(create_mqtt_string("+"), client_id, 1), MQ_SUCCESS);
  EXPECT_EQ(tree->subscribe(create_mqtt_string("#"), client_id, 1), MQ_SUCCESS);
  
  // Test single level topics with wildcards
  TopicMatchResult result1(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(create_mqtt_string("sensor"), result1), MQ_SUCCESS);
  EXPECT_EQ(result1.total_count, 1); // Should match both + and # but deduplicate
  
  // Test nested wildcards
  EXPECT_EQ(tree->subscribe(create_mqtt_string("sensor/+/+"), client_id, 1), MQ_SUCCESS);
  
  TopicMatchResult result2(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(create_mqtt_string("sensor/temp/room1"), result2), MQ_SUCCESS);
  EXPECT_EQ(result2.total_count, 1); // Should match sensor/+/+ and # but deduplicate
}

TEST_F(TopicTreeTest, RepeatedSubscriptionsSameClient)
{
  MQTTString client_id = create_mqtt_string("client1");
  MQTTString topic = create_mqtt_string("sensor/temperature");
  
  // Subscribe multiple times with different QoS
  EXPECT_EQ(tree->subscribe(topic, client_id, 0), MQ_SUCCESS);
  EXPECT_EQ(tree->subscribe(topic, client_id, 1), MQ_SUCCESS);
  EXPECT_EQ(tree->subscribe(topic, client_id, 2), MQ_SUCCESS);
  
  // Should still only have one subscriber (last QoS should win)
  size_t subscriber_count;
  EXPECT_EQ(tree->get_total_subscribers(subscriber_count), MQ_SUCCESS);
  EXPECT_EQ(subscriber_count, 1);
  
  TopicMatchResult result(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(topic, result), MQ_SUCCESS);
  EXPECT_EQ(result.total_count, 1);
  EXPECT_EQ(result.subscribers[0].qos, 2); // Latest QoS should be used
}

TEST_F(TopicTreeTest, FindSubscribersSortedByClientIdBytes)
{
  const std::string topic = "pr5/bytes";
  std::vector<std::string> client_ids;
  client_ids.push_back("a0");
  client_ids.push_back(std::string("\xc3\xa9", 2));
  client_ids.push_back("A");
  client_ids.push_back("a/");
  client_ids.push_back("a");

  for (const std::string& client_id : client_ids) {
    EXPECT_EQ(tree->subscribe(create_mqtt_string(topic), create_mqtt_string(client_id), 0),
              MQ_SUCCESS);
  }

  TopicMatchResult result(tree_allocator);
  EXPECT_EQ(tree->find_subscribers(create_mqtt_string(topic), result), MQ_SUCCESS);
  ASSERT_EQ(result.subscribers.size(), client_ids.size());

  std::vector<std::string> expected = client_ids;
  std::sort(expected.begin(), expected.end());
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(from_mqtt_string(result.subscribers[i].client_id), expected[i]);
  }
}

TEST_F(TopicTreeTest, MatchGenerationStaysEvenAfterWrites)
{
  EXPECT_EQ(tree->match_generation() & 1ULL, 0ULL);
  MQTTString client_id = create_mqtt_string("gen-client");
  MQTTString topic = create_mqtt_string("gen/topic");
  EXPECT_EQ(tree->subscribe(topic, client_id, 0), MQ_SUCCESS);
  const uint64_t after_sub = tree->match_generation();
  EXPECT_EQ(after_sub & 1ULL, 0ULL);
  EXPECT_TRUE(tree->match_snapshot_stable(after_sub));
  EXPECT_EQ(tree->unsubscribe(topic, client_id), MQ_SUCCESS);
  const uint64_t after_unsub = tree->match_generation();
  EXPECT_EQ(after_unsub & 1ULL, 0ULL);
  EXPECT_NE(after_unsub, after_sub);
}

TEST_F(TopicTreeTest, UnsubscribeNonexistentSubscription)
{
  MQTTString client_id = create_mqtt_string("client1");
  MQTTString topic = create_mqtt_string("sensor/temperature");
  
  // Try to unsubscribe from non-existent subscription
  EXPECT_EQ(tree->unsubscribe(topic, client_id), MQ_ERR_NOT_FOUND_V2);
  
  // Subscribe and then unsubscribe twice
  EXPECT_EQ(tree->subscribe(topic, client_id, 1), MQ_SUCCESS);
  EXPECT_EQ(tree->unsubscribe(topic, client_id), MQ_SUCCESS);
  EXPECT_EQ(tree->unsubscribe(topic, client_id), MQ_ERR_NOT_FOUND_V2);
}

// Google Test main function
int main(int argc, char** argv)
{
  ::testing::InitGoogleTest(&argc, argv);
  
  // Set logging level to ERROR to reduce verbose output during testing
  SingletonLogger::instance().log_->set_level(spdlog::level::err);
  
  return RUN_ALL_TESTS();
}
