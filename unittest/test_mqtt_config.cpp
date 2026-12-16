#include "mqtt_config.h"

#include <gtest/gtest.h>
#include <unistd.h>
#include <fstream>
#include <string>

namespace {

std::string write_yaml(const std::string& body)
{
  static int sequence = 0;
  const std::string path = "/tmp/mqtts-pr2-config-" + std::to_string(getpid()) + "-" +
                           std::to_string(++sequence) + ".yaml";
  std::ofstream output(path.c_str());
  output << body;
  output.close();
  return path;
}

}  // namespace

TEST(MqttConfigTest, ThreadCountZeroMeansHardwareConcurrency)
{
  const std::string path = write_yaml(
      "server:\n"
      "  port: 1883\n"
      "  max_connections: 10\n"
      "  backlog: 128\n"
      "  thread_count: 0\n");
  mqtt::ConfigManager manager;
  ASSERT_EQ(manager.load_from_file(path), 0) << manager.last_error();
  EXPECT_EQ(manager.get_config().server.thread_count, 0);
  EXPECT_GE(manager.get_config().effective_thread_count(), 1);
  ::unlink(path.c_str());
}

TEST(MqttConfigTest, NegativeThreadCountAndBacklogAreRejected)
{
  const std::string threads = write_yaml(
      "server:\n"
      "  port: 1883\n"
      "  thread_count: -1\n");
  mqtt::ConfigManager thread_manager;
  EXPECT_NE(thread_manager.load_from_file(threads), 0);
  EXPECT_NE(thread_manager.last_error().find("线程数"), std::string::npos);
  ::unlink(threads.c_str());

  const std::string backlog = write_yaml(
      "server:\n"
      "  port: 1883\n"
      "  thread_count: 1\n"
      "  backlog: 0\n");
  mqtt::ConfigManager backlog_manager;
  EXPECT_NE(backlog_manager.load_from_file(backlog), 0);
  EXPECT_NE(backlog_manager.last_error().find("backlog"), std::string::npos);
  ::unlink(backlog.c_str());
}

TEST(MqttConfigTest, QueueCapsAndBackpressureWait)
{
  const std::string path = write_yaml(
      "server:\n"
      "  port: 1883\n"
      "  thread_count: 1\n"
      "mqtt:\n"
      "  max_queued_messages_per_session: 32\n"
      "  max_queued_messages_per_thread: 64\n"
      "  publish_backpressure_max_wait_ms: 0\n");
  mqtt::ConfigManager manager;
  ASSERT_EQ(manager.load_from_file(path), 0) << manager.last_error();
  EXPECT_EQ(manager.get_config().mqtt.max_queued_messages_per_session, 32u);
  EXPECT_EQ(manager.get_config().mqtt.max_queued_messages_per_thread, 64u);
  EXPECT_EQ(manager.get_config().mqtt.publish_backpressure_max_wait_ms, 0);
  ::unlink(path.c_str());

  const std::string thread_below = write_yaml(
      "server:\n"
      "  port: 1883\n"
      "  thread_count: 1\n"
      "mqtt:\n"
      "  max_queued_messages_per_session: 80\n"
      "  max_queued_messages_per_thread: 10\n");
  mqtt::ConfigManager thread_manager;
  EXPECT_NE(thread_manager.load_from_file(thread_below), 0);
  EXPECT_NE(thread_manager.last_error().find("max_queued_messages_per_thread"), std::string::npos);
  ::unlink(thread_below.c_str());

  const std::string wait_high = write_yaml(
      "server:\n"
      "  port: 1883\n"
      "  thread_count: 1\n"
      "mqtt:\n"
      "  publish_backpressure_max_wait_ms: 5001\n");
  mqtt::ConfigManager wait_manager;
  EXPECT_NE(wait_manager.load_from_file(wait_high), 0);
  EXPECT_NE(wait_manager.last_error().find("publish_backpressure_max_wait_ms"), std::string::npos);
  ::unlink(wait_high.c_str());

  const std::string session_zero = write_yaml(
      "server:\n"
      "  port: 1883\n"
      "  thread_count: 1\n"
      "mqtt:\n"
      "  max_queued_messages_per_session: 0\n");
  mqtt::ConfigManager session_manager;
  EXPECT_NE(session_manager.load_from_file(session_zero), 0);
  EXPECT_NE(session_manager.last_error().find("max_queued_messages_per_session"),
            std::string::npos);
  ::unlink(session_zero.c_str());
}

int main(int argc, char** argv)
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
