#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "mqtt_define.h"
#include "mqtt_protocol_handler.h"

namespace {

std::vector<uint8_t> encode_remaining(uint32_t value)
{
  std::vector<uint8_t> encoded;
  do {
    uint8_t byte = static_cast<uint8_t>(value % 128);
    value /= 128;
    if (value != 0) {
      byte = static_cast<uint8_t>(byte | 0x80);
    }
    encoded.push_back(byte);
  } while (value != 0);
  return encoded;
}

std::vector<uint8_t> qos0_publish(const char* topic, const char* payload)
{
  const std::string topic_text(topic);
  const std::string payload_text(payload);
  std::vector<uint8_t> body;
  body.push_back(static_cast<uint8_t>((topic_text.size() >> 8) & 0xff));
  body.push_back(static_cast<uint8_t>(topic_text.size() & 0xff));
  body.insert(body.end(), topic_text.begin(), topic_text.end());
  body.insert(body.end(), payload_text.begin(), payload_text.end());
  std::vector<uint8_t> packet;
  packet.push_back(0x30);
  const std::vector<uint8_t> length = encode_remaining(static_cast<uint32_t>(body.size()));
  packet.insert(packet.end(), length.begin(), length.end());
  packet.insert(packet.end(), body.begin(), body.end());
  return packet;
}

}  // namespace

TEST(FramePacketTest, IncompleteHeaderNeedsMore)
{
  const uint8_t type_only[] = {0x30};
  size_t packet_size = 1;
  size_t header_size = 1;
  uint32_t remaining_length = 1;
  EXPECT_EQ(MQ_SUCCESS, mqtt::frame_packet(type_only, sizeof(type_only), 1024, packet_size,
                                           header_size, remaining_length));
  EXPECT_EQ(0u, packet_size);

  const uint8_t continued[] = {0x30, 0x80};
  packet_size = 1;
  header_size = 1;
  remaining_length = 1;
  EXPECT_EQ(MQ_SUCCESS, mqtt::frame_packet(continued, sizeof(continued), 1024, packet_size,
                                           header_size, remaining_length));
  EXPECT_EQ(0u, packet_size);
  EXPECT_EQ(0u, header_size);
}

TEST(FramePacketTest, RemainingLengthBoundaries)
{
  const uint32_t values[] = {0, 127, 128, 16383, 16384, 2097151, 2097152, 268435455};
  const size_t headers[] = {2, 2, 3, 3, 4, 4, 5, 5};
  const size_t limit = 268435460;
  for (size_t index = 0; index < sizeof(values) / sizeof(values[0]); ++index) {
    std::vector<uint8_t> data;
    data.push_back(0x30);
    const std::vector<uint8_t> length = encode_remaining(values[index]);
    data.insert(data.end(), length.begin(), length.end());
    size_t packet_size = 0;
    size_t header_size = 0;
    uint32_t remaining_length = 0;
    const int ret = mqtt::frame_packet(data.data(), data.size(), limit, packet_size, header_size,
                                       remaining_length);
    EXPECT_EQ(MQ_SUCCESS, ret) << values[index];
    EXPECT_EQ(headers[index], header_size) << values[index];
    EXPECT_EQ(values[index], remaining_length) << values[index];
    if (values[index] == 0) {
      EXPECT_EQ(headers[index], packet_size) << values[index];
    } else {
      EXPECT_EQ(0u, packet_size) << values[index];
    }
  }
}

TEST(FramePacketTest, FiveByteLengthIsMalformed)
{
  const uint8_t data[] = {0x30, 0xff, 0xff, 0xff, 0xff, 0x01};
  size_t packet_size = 0;
  size_t header_size = 0;
  uint32_t remaining_length = 0;
  EXPECT_EQ(MQ_ERR_PACKET_INVALID, mqtt::frame_packet(data, sizeof(data), 1024, packet_size,
                                                      header_size, remaining_length));
}

TEST(FramePacketTest, TooLargeDetectedBeforeBody)
{
  const uint8_t data[] = {0x30, 0x80, 0x10};
  size_t packet_size = 1;
  size_t header_size = 1;
  uint32_t remaining_length = 1;
  EXPECT_EQ(MQ_ERR_PACKET_TOO_LARGE, mqtt::frame_packet(data, sizeof(data), 1024, packet_size,
                                                        header_size, remaining_length));
}

TEST(FramePacketTest, ZeroLengthPacketCompletes)
{
  const uint8_t data[] = {0xc0, 0x00};
  size_t packet_size = 0;
  size_t header_size = 0;
  uint32_t remaining_length = 1;
  EXPECT_EQ(MQ_SUCCESS, mqtt::frame_packet(data, sizeof(data), 1024, packet_size, header_size,
                                           remaining_length));
  EXPECT_EQ(2u, packet_size);
}

TEST(FramePacketTest, MultiplePacketsFramedSequentially)
{
  const std::vector<uint8_t> first = qos0_publish("a", "1");
  const std::vector<uint8_t> second = qos0_publish("b", "22");
  const std::vector<uint8_t> third = qos0_publish("c", "333");
  std::vector<uint8_t> stream = first;
  stream.insert(stream.end(), second.begin(), second.end());
  stream.insert(stream.end(), third.begin(), third.end());
  const size_t expect[] = {first.size(), second.size(), third.size()};
  size_t offset = 0;
  for (size_t index = 0; index < 3; ++index) {
    size_t packet_size = 0;
    size_t header_size = 0;
    uint32_t remaining_length = 0;
    EXPECT_EQ(MQ_SUCCESS, mqtt::frame_packet(stream.data() + offset, stream.size() - offset, 4096,
                                             packet_size, header_size, remaining_length));
    EXPECT_EQ(expect[index], packet_size) << index;
    offset += packet_size;
  }
  EXPECT_EQ(stream.size(), offset);
}

int main(int argc, char** argv)
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
