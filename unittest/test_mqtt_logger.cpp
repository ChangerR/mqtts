#include "logger.h"

#include <gtest/gtest.h>
#include <string>

#include <spdlog/spdlog.h>
#include "mqtt_config.h"

namespace {

int g_counter_calls = 0;

int counter_fn()
{
  ++g_counter_calls;
  return g_counter_calls;
}

struct CountingBytes
{
  static int built;
  CountingBytes() { ++built; }
  unsigned char operator[](size_t index) const
  {
    static const char kText[] = "0123456789abcdef";
    return static_cast<unsigned char>(kText[index]);
  }
};

int CountingBytes::built = 0;

mqtt::LogConfig info_config()
{
  mqtt::LogConfig config;
  config.level = "info";
  config.file_path.clear();
  config.flush_immediately = false;
  return config;
}

int configure_info()
{
  spdlog::drop("multi_sink");
  spdlog::drop("console");
  return SingletonLogger::instance().configure(info_config());
}

}  // namespace

TEST(MqttLoggerTest, DisabledLevelSkipsArgumentEvaluation)
{
  ASSERT_EQ(0, configure_info());
  g_counter_calls = 0;
  LOG_DEBUG("{}", counter_fn());
  EXPECT_EQ(0, g_counter_calls);

  LOG->set_level(spdlog::level::debug);
  LOG_DEBUG("{}", counter_fn());
  EXPECT_EQ(1, g_counter_calls);
}

TEST(MqttLoggerTest, HexdumpSkippedWhenDisabled)
{
  ASSERT_EQ(0, configure_info());
  CountingBytes::built = 0;
  LOG_HEXDUMP(CountingBytes(), static_cast<size_t>(16));
  EXPECT_EQ(0, CountingBytes::built);
}

int main(int argc, char** argv)
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
