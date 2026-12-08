#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "mqtt_allocator.h"
#include "mqtt_retain_store.h"
#include "mqtt_stl_allocator.h"

namespace {

using clock_type = std::chrono::steady_clock;

mqtt::PublishPacket publish(MQTTAllocator* allocator, const std::string& topic, const std::string& payload,
                            uint8_t qos = 0)
{
  mqtt::PublishPacket packet(allocator);
  packet.retain = true;
  packet.qos = qos;
  packet.topic_name = mqtt::to_mqtt_string(topic, allocator);
  packet.payload = mqtt::to_mqtt_bytes(std::vector<uint8_t>(payload.begin(), payload.end()), allocator);
  return packet;
}

mqtt::RetainConfig limits_of(size_t messages, size_t payload, size_t total)
{
  mqtt::RetainConfig limits;
  limits.max_messages = messages;
  limits.max_payload_bytes = payload;
  limits.max_total_bytes = total;
  limits.max_deliver_per_subscribe = 1000;
  return limits;
}

std::vector<std::string> topics_of(const mqtt::RetainMatchResult& matched)
{
  std::vector<std::string> topics;
  for (size_t i = 0; i < matched.messages.size(); ++i) {
    topics.push_back(mqtt::from_mqtt_string(matched.messages[i].content->topic_name));
  }
  return topics;
}

const int kPruneSeed = 6;

std::vector<std::string> split_topic(const std::string& topic)
{
  std::vector<std::string> parts;
  std::string current;
  for (size_t i = 0; i < topic.size(); ++i) {
    if (topic[i] == '/') {
      parts.push_back(current);
      current.clear();
    } else {
      current.push_back(topic[i]);
    }
  }
  parts.push_back(current);
  return parts;
}

bool match_parts(const std::vector<std::string>& filter, const std::vector<std::string>& topic,
                 size_t filter_index, size_t topic_index, bool root_level)
{
  bool ret = false;
  if (filter_index == filter.size()) {
    ret = topic_index == topic.size();
  } else if (filter[filter_index] == "#") {
    if (filter_index + 1 == filter.size()) {
      const bool dollar = root_level && topic_index < topic.size() && !topic[topic_index].empty() &&
                          topic[topic_index][0] == '$';
      ret = !dollar;
    }
  } else if (topic_index < topic.size() && filter[filter_index] == "+") {
    const bool dollar = root_level && !topic[topic_index].empty() && topic[topic_index][0] == '$';
    if (!dollar) {
      ret = match_parts(filter, topic, filter_index + 1, topic_index + 1, false);
    }
  } else if (topic_index < topic.size() && filter[filter_index] == topic[topic_index]) {
    ret = match_parts(filter, topic, filter_index + 1, topic_index + 1, false);
  }
  return ret;
}

struct BruteMatch
{
  std::vector<std::string> topics;
  bool truncated;

  BruteMatch() : truncated(false) {}
};

BruteMatch brute_match(const std::vector<std::string>& all, const std::string& filter, size_t limit)
{
  BruteMatch ret;
  std::vector<std::string> matched;
  const std::vector<std::string> filter_parts = split_topic(filter);
  for (size_t i = 0; i < all.size(); ++i) {
    if (match_parts(filter_parts, split_topic(all[i]), 0, 0, true)) {
      matched.push_back(all[i]);
    }
  }
  std::sort(matched.begin(), matched.end());
  if (limit == 0) {
    ret.truncated = !matched.empty();
  } else if (matched.size() > limit) {
    ret.truncated = true;
    matched.resize(limit);
    ret.topics.swap(matched);
  } else {
    ret.topics.swap(matched);
  }
  return ret;
}

std::string join_segments(const std::vector<std::string>& parts)
{
  std::string topic;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i != 0) {
      topic.push_back('/');
    }
    topic += parts[i];
  }
  return topic;
}

std::vector<std::string> prune_corpus(size_t count)
{
  const char* fixed[] = {
      "!",           "0",    "a0",   "a!",    "a",       "a/b",   "a/c", "a/$b", "a/a!",  "a/a",
      "a/a/x",       "p/a",  "p/a!", "p/a/x", "b/a",     "b/b",   "!/0", "0/a!", "a0/a!", "a!/0/a0",
      "$sys/hidden", "a//b", "/foo", "/",     "x/y/z/w", "a/b/c", "m",   "m/b",  "c/x"};
  std::set<std::string> unique;
  for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); ++i) {
    unique.insert(fixed[i]);
  }
  std::mt19937 rng(kPruneSeed);
  const char chars[] = "!0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz._~";
  const char* specials[] = {"!", "0", "a0", "a!", "a", "b", "", ".", "z", "A"};
  std::uniform_int_distribution<int> depth_dist(1, 4);
  std::uniform_int_distribution<int> kind_dist(0, 12);
  std::uniform_int_distribution<int> special_dist(0, 9);
  std::uniform_int_distribution<int> len_dist(1, 3);
  std::uniform_int_distribution<int> char_dist(0, static_cast<int>(sizeof(chars) - 2));
  while (unique.size() < count) {
    const int depth = depth_dist(rng);
    std::vector<std::string> parts;
    for (int level = 0; level < depth; ++level) {
      std::string segment;
      const int kind = kind_dist(rng);
      if (kind < 6) {
        segment = specials[special_dist(rng)];
      } else {
        const int len = len_dist(rng);
        for (int ch = 0; ch < len; ++ch) {
          segment.push_back(chars[char_dist(rng)]);
        }
      }
      if (kind == 11) {
        segment.insert(0, "$");
      }
      parts.push_back(segment);
    }
    const std::string topic = join_segments(parts);
    if (!topic.empty()) {
      unique.insert(topic);
    }
  }
  return std::vector<std::string>(unique.begin(), unique.end());
}

}  // namespace

TEST(RetainHandling, ZeroAlwaysOneIfNewTwoNever)
{
  EXPECT_TRUE(mqtt::retain_handling_delivers(0, false));
  EXPECT_TRUE(mqtt::retain_handling_delivers(0, true));
  EXPECT_TRUE(mqtt::retain_handling_delivers(1, false));
  EXPECT_FALSE(mqtt::retain_handling_delivers(1, true));
  EXPECT_FALSE(mqtt::retain_handling_delivers(2, false));
  EXPECT_FALSE(mqtt::retain_handling_delivers(2, true));
}

TEST(RetainStore, ReplaceDeleteMatchAndDollar)
{
  MQTTAllocator allocator("retain-unit", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
  mqtt::RetainStore store(&allocator);
  const mqtt::MQTTString sender = mqtt::to_mqtt_string("pub", &allocator);
  const mqtt::RetainConfig limits = limits_of(100, 1000, 100000);
  const auto now = clock_type::time_point(std::chrono::seconds(10));

  mqtt::PublishPacket first = publish(&allocator, "a/b", "one");
  const mqtt::RetainWriteResult stored = store.store(first, sender, limits, now);
  EXPECT_EQ(stored.kind, mqtt::RetainWriteResult::Stored);
  EXPECT_EQ(stored.message_delta, 1);
  EXPECT_EQ(store.message_count(), 1u);
  EXPECT_EQ(store.total_bytes(), 3u);

  mqtt::PublishPacket replacement = publish(&allocator, "a/b", "two!", 1);
  const mqtt::RetainWriteResult replaced = store.store(replacement, sender, limits, now);
  EXPECT_EQ(replaced.kind, mqtt::RetainWriteResult::Replaced);
  EXPECT_EQ(replaced.message_delta, 0);
  EXPECT_EQ(replaced.byte_delta, 1);
  EXPECT_EQ(store.total_bytes(), 4u);

  store.store(publish(&allocator, "a/c", "c"), sender, limits, now);
  store.store(publish(&allocator, "a/b/c", "deep"), sender, limits, now);
  store.store(publish(&allocator, "sport", "root"), sender, limits, now);
  store.store(publish(&allocator, "sport/tennis", "ball"), sender, limits, now);
  store.store(publish(&allocator, "$sys/a", "secret"), sender, limits, now);
  store.store(publish(&allocator, "a/$b", "money"), sender, limits, now);

  const mqtt::RetainMatchResult plus = store.match("a/+", 10, now);
  EXPECT_EQ(topics_of(plus), (std::vector<std::string>{"a/$b", "a/b", "a/c"}));
  EXPECT_FALSE(plus.truncated);
  EXPECT_EQ(plus.messages[1].content->qos, 1);
  EXPECT_TRUE(plus.messages[1].content->retain);

  const mqtt::RetainMatchResult hash = store.match("a/#", 10, now);
  EXPECT_EQ(topics_of(hash), (std::vector<std::string>{"a/$b", "a/b", "a/b/c", "a/c"}));

  const mqtt::RetainMatchResult sport = store.match("sport/#", 10, now);
  EXPECT_EQ(topics_of(sport), (std::vector<std::string>{"sport", "sport/tennis"}));

  const mqtt::RetainMatchResult root = store.match("#", 10, now);
  const std::vector<std::string> root_topics = topics_of(root);
  EXPECT_EQ(std::find(root_topics.begin(), root_topics.end(), "$sys/a"), root_topics.end());
  EXPECT_NE(std::find(root_topics.begin(), root_topics.end(), "a/b"), root_topics.end());

  const mqtt::RetainMatchResult single = store.match("+", 10, now);
  const std::vector<std::string> single_topics = topics_of(single);
  EXPECT_EQ(std::find(single_topics.begin(), single_topics.end(), "$sys"), single_topics.end());
  EXPECT_EQ(std::find(single_topics.begin(), single_topics.end(), "$sys/a"), single_topics.end());

  const mqtt::RetainMatchResult system = store.match("$sys/#", 10, now);
  EXPECT_EQ(topics_of(system), (std::vector<std::string>{"$sys/a"}));

  mqtt::PublishPacket clear = publish(&allocator, "a/c", "");
  const mqtt::RetainWriteResult removed = store.store(clear, sender, limits, now);
  EXPECT_EQ(removed.kind, mqtt::RetainWriteResult::Removed);
  EXPECT_EQ(topics_of(store.match("a/c", 10, now)).size(), 0u);

  const mqtt::RetainMatchResult truncated = store.match("#", 1, now);
  EXPECT_TRUE(truncated.truncated);
  ASSERT_EQ(truncated.messages.size(), 1u);
  EXPECT_EQ(mqtt::from_mqtt_string(truncated.messages[0].content->topic_name), "a/$b");
}

TEST(RetainStore, ExpiryAndLimits)
{
  MQTTAllocator allocator("retain-limits", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
  mqtt::RetainStore store(&allocator);
  const mqtt::MQTTString sender = mqtt::to_mqtt_string("pub", &allocator);
  mqtt::RetainConfig limits = limits_of(2, 4, 6);
  const auto now = clock_type::time_point(std::chrono::seconds(50));

  mqtt::PublishPacket expiring = publish(&allocator, "t/exp", "x");
  expiring.properties.has_message_expiry_interval = true;
  expiring.properties.message_expiry_interval = 5;
  EXPECT_EQ(store.store(expiring, sender, limits, now).kind, mqtt::RetainWriteResult::Stored);
  EXPECT_EQ(store.match("t/exp", 10, now + std::chrono::seconds(4)).messages.size(), 1u);
  const mqtt::RetainMatchResult expired = store.match("t/exp", 10, now + std::chrono::seconds(5));
  EXPECT_TRUE(expired.messages.empty());
  EXPECT_EQ(expired.message_delta, -1);
  EXPECT_EQ(store.message_count(), 0u);

  mqtt::PublishPacket immediate = publish(&allocator, "t/now", "x");
  immediate.properties.has_message_expiry_interval = true;
  immediate.properties.message_expiry_interval = 0;
  EXPECT_EQ(store.store(immediate, sender, limits, now).kind, mqtt::RetainWriteResult::Absent);

  EXPECT_EQ(store.store(publish(&allocator, "t/a", "aa"), sender, limits, now).kind,
            mqtt::RetainWriteResult::Stored);
  EXPECT_EQ(store.store(publish(&allocator, "t/b", "bb"), sender, limits, now).kind,
            mqtt::RetainWriteResult::Stored);
  const mqtt::RetainWriteResult count = store.store(publish(&allocator, "t/c", "c"), sender, limits, now);
  EXPECT_EQ(count.kind, mqtt::RetainWriteResult::Rejected);
  EXPECT_STREQ(count.warn, "retained message count limit");
  EXPECT_EQ(store.message_count(), 2u);
  EXPECT_TRUE(store.store(publish(&allocator, "t/c", "c"), sender, limits, now).warn == nullptr);

  mqtt::RetainConfig bytes = limits_of(10, 4, 3);
  MQTTAllocator allocator2("retain-bytes", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
  mqtt::RetainStore byte_store(&allocator2);
  EXPECT_EQ(byte_store.store(publish(&allocator2, "b/a", "abc"), sender, bytes, now).kind,
            mqtt::RetainWriteResult::Stored);
  EXPECT_EQ(byte_store.store(publish(&allocator2, "b/b", "z"), sender, bytes, now).kind,
            mqtt::RetainWriteResult::Rejected);
  ASSERT_EQ(byte_store.match("b/a", 1, now).messages.size(), 1u);
  EXPECT_EQ(byte_store.match("b/a", 1, now).messages[0].content->payload.size(), 3u);

  const mqtt::RetainWriteResult shrunk =
      byte_store.store(publish(&allocator2, "b/a", "z"), sender, bytes, now);
  EXPECT_EQ(shrunk.kind, mqtt::RetainWriteResult::Replaced);
  EXPECT_EQ(byte_store.total_bytes(), 1u);
  EXPECT_EQ(byte_store.store(publish(&allocator2, "b/a", "abcd"), sender, bytes, now).kind,
            mqtt::RetainWriteResult::Rejected);
  EXPECT_EQ(byte_store.total_bytes(), 1u);
  EXPECT_EQ(byte_store.store(publish(&allocator2, "b/wide", "12345"), sender, bytes, now).kind,
            mqtt::RetainWriteResult::Rejected);
}

TEST(RetainStore, LeadingEmptyLevelImmediateExpiryAndQuota)
{
  MQTTAllocator allocator("retain-slash", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
  mqtt::RetainStore store(&allocator);
  const mqtt::MQTTString sender = mqtt::to_mqtt_string("pub", &allocator);
  const mqtt::RetainConfig limits = limits_of(10, 100, 1000);
  const auto now = clock_type::time_point(std::chrono::seconds(10));

  mqtt::PublishPacket slash = publish(&allocator, "/", "root");
  mqtt::PublishPacket slash_foo = publish(&allocator, "/foo", "bar");
  slash_foo.properties.has_message_expiry_interval = true;
  slash_foo.properties.message_expiry_interval = 2;
  EXPECT_EQ(store.store(slash, sender, limits, now).kind, mqtt::RetainWriteResult::Stored);
  EXPECT_EQ(store.store(slash_foo, sender, limits, now).kind, mqtt::RetainWriteResult::Stored);
  EXPECT_EQ(topics_of(store.match("/", 10, now)), (std::vector<std::string>{"/"}));
  EXPECT_EQ(topics_of(store.match("/foo", 10, now)), (std::vector<std::string>{"/foo"}));
  EXPECT_EQ(topics_of(store.match("+/+", 10, now)), (std::vector<std::string>{"/", "/foo"}));
  EXPECT_EQ(topics_of(store.match("#", 10, now)), (std::vector<std::string>{"/", "/foo"}));

  const mqtt::RetainMatchResult expired = store.match("/foo", 10, now + std::chrono::seconds(2));
  EXPECT_TRUE(expired.messages.empty());
  EXPECT_EQ(expired.message_delta, -1);
  EXPECT_EQ(store.message_count(), 1u);
  EXPECT_EQ(topics_of(store.match("#", 10, now + std::chrono::seconds(2))),
            (std::vector<std::string>{"/"}));

  mqtt::PublishPacket immediate = publish(&allocator, "/", "gone");
  immediate.properties.has_message_expiry_interval = true;
  immediate.properties.message_expiry_interval = 0;
  EXPECT_EQ(store.store(immediate, sender, limits, now).kind, mqtt::RetainWriteResult::Removed);
  EXPECT_EQ(store.message_count(), 0u);
  EXPECT_TRUE(store.match("/", 10, now).messages.empty());

  mqtt::RetainConfig tight = limits_of(1, 100, 1000);
  mqtt::PublishPacket short_lived = publish(&allocator, "quota/old", "x");
  short_lived.properties.has_message_expiry_interval = true;
  short_lived.properties.message_expiry_interval = 1;
  EXPECT_EQ(store.store(short_lived, sender, tight, now).kind, mqtt::RetainWriteResult::Stored);
  const mqtt::RetainWriteResult freed =
      store.store(publish(&allocator, "quota/new", "y"), sender, tight, now + std::chrono::seconds(1));
  EXPECT_EQ(freed.kind, mqtt::RetainWriteResult::Stored);
  EXPECT_EQ(freed.message_delta, 0);
  EXPECT_EQ(store.message_count(), 1u);
  EXPECT_EQ(topics_of(store.match("quota/+", 10, now + std::chrono::seconds(1))),
            (std::vector<std::string>{"quota/new"}));
}

TEST(RetainStore, ConcurrentReadersAndWriters)
{
  MQTTAllocator allocator("retain-race", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
  mqtt::RetainStore store(&allocator);
  const mqtt::MQTTString sender = mqtt::to_mqtt_string("pub", &allocator);
  const mqtt::RetainConfig limits = limits_of(1000, 100, 100000);
  std::atomic<bool> failed(false);
  std::vector<std::thread> threads;
  for (int id = 0; id < 4; ++id) {
    threads.push_back(std::thread([&, id]() {
      try {
        for (int i = 0; i < 100; ++i) {
          const std::string topic = "c/" + std::to_string((id + i) % 8);
          const auto now = clock_type::now();
          if (i % 11 == 0) {
            store.store(publish(&allocator, topic, ""), sender, limits, now);
          } else {
            store.store(publish(&allocator, topic, "v" + std::to_string(i)), sender, limits, now);
          }
          const mqtt::RetainMatchResult matched = store.match("c/+", 20, now);
          if (matched.messages.size() > 8) {
            failed.store(true);
          }
        }
      } catch (...) {
        failed.store(true);
      }
    }));
  }
  for (size_t i = 0; i < threads.size(); ++i) {
    threads[i].join();
  }
  EXPECT_FALSE(failed.load());
  EXPECT_LE(store.message_count(), 8u);
}

TEST(RetainStore, ExpiryIndexFollowsReplaceRemoveAndInstall)
{
  MQTTAllocator allocator("retain-index", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
  mqtt::RetainStore store(&allocator);
  const mqtt::MQTTString sender = mqtt::to_mqtt_string("pub", &allocator);
  const mqtt::RetainConfig limits = limits_of(100, 100, 10000);
  const auto now = clock_type::time_point(std::chrono::seconds(100));

  mqtt::PublishPacket short_lived = publish(&allocator, "e/a", "1");
  short_lived.properties.has_message_expiry_interval = true;
  short_lived.properties.message_expiry_interval = 2;
  store.store(short_lived, sender, limits, now);
  // 换成不过期的值后，旧的到期时间不能再把它删掉。
  store.store(publish(&allocator, "e/a", "forever"), sender, limits, now);
  mqtt::PublishPacket longer = publish(&allocator, "e/b", "2");
  longer.properties.has_message_expiry_interval = true;
  longer.properties.message_expiry_interval = 2;
  store.store(longer, sender, limits, now);
  longer.properties.message_expiry_interval = 20;
  store.store(longer, sender, limits, now);
  mqtt::PublishPacket removed = publish(&allocator, "e/c", "3");
  removed.properties.has_message_expiry_interval = true;
  removed.properties.message_expiry_interval = 1;
  store.store(removed, sender, limits, now);
  store.remove("e/c");
  EXPECT_EQ(store.message_count(), 2u);

  const mqtt::RetainWriteResult later =
      store.store(publish(&allocator, "e/d", "4"), sender, limits, now + std::chrono::seconds(5));
  EXPECT_EQ(later.message_delta, 1);
  EXPECT_EQ(store.message_count(), 3u);
  EXPECT_EQ(topics_of(store.match("e/+", 10, now + std::chrono::seconds(5))),
            (std::vector<std::string>{"e/a", "e/b", "e/d"}));

  mqtt::RetainedCopy previous;
  ASSERT_TRUE(store.peek("e/b", previous, now));
  store.store(publish(&allocator, "e/b", "replacement"), sender, limits, now);
  EXPECT_EQ(store.install(previous).kind, mqtt::RetainWriteResult::Replaced);
  const mqtt::RetainWriteResult reclaimed =
      store.store(publish(&allocator, "e/z", "z"), sender, limits, now + std::chrono::seconds(20));
  EXPECT_EQ(reclaimed.message_delta, 0);
  EXPECT_EQ(store.message_count(), 3u);
  EXPECT_EQ(topics_of(store.match("e/+", 10, now + std::chrono::seconds(20))),
            (std::vector<std::string>{"e/a", "e/d", "e/z"}));
}

// 回归：写入曾在写锁内遍历整棵树，库越大越慢（10 万条时单次写入 10 ms 以上）。
TEST(RetainStore, WriteCostDoesNotGrowWithStoreSize)
{
  MQTTAllocator allocator("retain-scale", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
  mqtt::RetainStore store(&allocator);
  const mqtt::MQTTString sender = mqtt::to_mqtt_string("pub", &allocator);
  const mqtt::RetainConfig limits = limits_of(200000, 100, size_t(1) << 32);
  const auto now = clock_type::now();
  const int total = 100000;
  const int batch = 2000;
  std::vector<mqtt::PublishPacket> packets;
  packets.reserve(total);
  for (int i = 0; i < total; ++i) {
    packets.push_back(publish(&allocator, "s/" + std::to_string(i % 100) + "/" + std::to_string(i), "v"));
  }
  auto timed = [&](int from) {
    const auto start = clock_type::now();
    for (int i = from; i < from + batch; ++i) {
      store.store(packets[i], sender, limits, now);
    }
    return std::chrono::duration<double, std::micro>(clock_type::now() - start).count() / batch;
  };
  const double first = timed(0);
  for (int i = batch; i < total - batch; ++i) {
    store.store(packets[i], sender, limits, now);
  }
  const double last = timed(total - batch);
  EXPECT_EQ(store.message_count(), static_cast<size_t>(total));
  std::printf("retain write: %.2f us/op at empty, %.2f us/op at %d entries\n", first, last, total);
  EXPECT_LT(last, first * 20 + 20.0);
}

TEST(RetainStore, PrunedMatchEqualsBruteForce)
{
  const std::vector<std::string> sample = {"a/b",          "a/c",    "a/b/c", "sport",
                                           "sport/tennis", "$sys/a", "a/$b"};
  EXPECT_EQ(brute_match(sample, "a/+", 10).topics,
            (std::vector<std::string>{"a/$b", "a/b", "a/c"}));
  EXPECT_EQ(brute_match(sample, "a/#", 10).topics,
            (std::vector<std::string>{"a/$b", "a/b", "a/b/c", "a/c"}));
  EXPECT_EQ(brute_match(sample, "sport/#", 10).topics,
            (std::vector<std::string>{"sport", "sport/tennis"}));
  EXPECT_EQ(brute_match(sample, "#", 10).topics,
            (std::vector<std::string>{"a/$b", "a/b", "a/b/c", "a/c", "sport", "sport/tennis"}));
  EXPECT_EQ(brute_match(sample, "#", 1).topics, (std::vector<std::string>{"a/$b"}));
  EXPECT_TRUE(brute_match(sample, "#", 1).truncated);
  const std::vector<std::string> bang = {"p/a/x", "p/a!", "p/a"};
  EXPECT_EQ(brute_match(bang, "p/#", 2).topics, (std::vector<std::string>{"p/a", "p/a!"}));
  EXPECT_TRUE(brute_match(bang, "p/#", 2).truncated);

  MQTTAllocator allocator("retain-prune", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
  mqtt::RetainStore store(&allocator);
  const mqtt::MQTTString sender = mqtt::to_mqtt_string("pr6-brute-pub", &allocator);
  const mqtt::RetainConfig limits = limits_of(10000, 100, 1000000);
  const auto now = clock_type::time_point(std::chrono::seconds(6));
  const std::vector<std::string> topics = prune_corpus(5000);
  for (size_t i = 0; i < topics.size(); ++i) {
    const mqtt::RetainWriteResult stored =
        store.store(publish(&allocator, topics[i], "v"), sender, limits, now);
    EXPECT_EQ(stored.kind, mqtt::RetainWriteResult::Stored) << topics[i];
  }
  EXPECT_EQ(store.message_count(), topics.size());

  const char* filters[] = {"#", "a/#", "+/b", "+/+/#", "a/+"};
  const size_t limits_n[] = {1, 7, 100, 10000};
  for (size_t fi = 0; fi < sizeof(filters) / sizeof(filters[0]); ++fi) {
    for (size_t li = 0; li < sizeof(limits_n) / sizeof(limits_n[0]); ++li) {
      const BruteMatch expected = brute_match(topics, filters[fi], limits_n[li]);
      const mqtt::RetainMatchResult matched = store.match(filters[fi], limits_n[li], now);
      EXPECT_EQ(topics_of(matched), expected.topics) << filters[fi] << " limit " << limits_n[li];
      EXPECT_EQ(matched.truncated, expected.truncated) << filters[fi] << " limit " << limits_n[li];
    }
  }
}

TEST(RetainStore, SiblingWithBangSortsBeforeSlash)
{
  MQTTAllocator allocator("retain-bang", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
  mqtt::RetainStore store(&allocator);
  const mqtt::MQTTString sender = mqtt::to_mqtt_string("pr6-bang-pub", &allocator);
  const mqtt::RetainConfig limits = limits_of(10, 100, 1000);
  const auto now = clock_type::time_point(std::chrono::seconds(6));
  EXPECT_EQ(store.store(publish(&allocator, "p/a/x", "x"), sender, limits, now).kind,
            mqtt::RetainWriteResult::Stored);
  EXPECT_EQ(store.store(publish(&allocator, "p/a!", "!"), sender, limits, now).kind,
            mqtt::RetainWriteResult::Stored);
  EXPECT_EQ(store.store(publish(&allocator, "p/a", "a"), sender, limits, now).kind,
            mqtt::RetainWriteResult::Stored);
  const mqtt::RetainMatchResult matched = store.match("p/#", 2, now);
  EXPECT_EQ(topics_of(matched), (std::vector<std::string>{"p/a", "p/a!"}));
  EXPECT_TRUE(matched.truncated);
}

TEST(RetainStore, LargeStoreWildcardIsFast)
{
  MQTTAllocator allocator("retain-fast", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
  mqtt::RetainStore store(&allocator);
  const mqtt::MQTTString sender = mqtt::to_mqtt_string("pr6-fast-pub", &allocator);
  const mqtt::RetainConfig limits = limits_of(200000, 100, size_t(1) << 32);
  const auto now = clock_type::time_point(std::chrono::seconds(6));
  const int total = 100000;
  const size_t deliver = 1000;
  std::vector<std::string> topics;
  topics.reserve(static_cast<size_t>(total));
  for (int i = 0; i < total; ++i) {
    topics.push_back("store/" + std::to_string(i));
    store.store(publish(&allocator, topics.back(), "v"), sender, limits, now);
  }
  EXPECT_EQ(store.message_count(), static_cast<size_t>(total));
  std::vector<double> elapsed;
  mqtt::RetainMatchResult matched;
  for (int i = 0; i < 5; ++i) {
    const auto start = clock_type::now();
    matched = store.match("store/#", deliver, now);
    elapsed.push_back(std::chrono::duration<double, std::milli>(clock_type::now() - start).count());
  }
  std::sort(elapsed.begin(), elapsed.end());
  const double median = elapsed[2];
  std::printf("retain wildcard match median %.3f ms (samples", median);
  for (size_t i = 0; i < elapsed.size(); ++i) {
    std::printf(" %.3f", elapsed[i]);
  }
  std::printf(")\n");
  EXPECT_LT(median, 5.0);
  std::sort(topics.begin(), topics.end());
  topics.resize(deliver);
  EXPECT_EQ(topics_of(matched), topics);
  EXPECT_TRUE(matched.truncated);
}
