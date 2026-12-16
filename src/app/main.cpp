#include <unistd.h>
#include <fstream>
#include <iostream>
#include <thread>
#include <memory>
#include "version.h"
#include "logger.h"
#include "mqtt_config.h"
#include "mqtt_server.h"
#include "mqtt_session_manager_v2.h"
#include "mqtt_process_monitor.h"
#include "mqtt_auth_factory.h"

int run_mqtt_server(const mqtt::Config& config)
{
  int ret = MQ_SUCCESS;
  std::unique_ptr<mqtt::auth::AuthManager> auth_manager;
  if (mqtt::auth::configure_auth(config.auth, MQ_MEM_MANAGER.get_root_allocator(), auth_manager) !=
      MQ_SUCCESS) {
    LOG_ERROR("Authentication configuration failed; refusing to open listener");
    ret = 1;
  } else {
    // 初始化全局会话管理器
    mqtt::GlobalSessionManager& session_manager = mqtt::GlobalSessionManagerInstance::instance();
    session_manager.set_implicit_no_local(config.mqtt.implicit_no_local);
    session_manager.set_retain_available(config.mqtt.retain_available);
    session_manager.set_retain_config(config.retain);
    session_manager.set_queue_config(config.mqtt.max_queued_messages_per_session,
                                     config.mqtt.max_queued_messages_per_thread,
                                     config.mqtt.publish_backpressure_max_wait_ms);

    try {
      session_manager.configure_persistence(config.persistence);
    } catch (const std::exception& error) {
      LOG_ERROR("Persistence initialization failed: {}", error.what());
      ret = 1;
    }

    if (ret == MQ_SUCCESS) {
      std::vector<std::thread> threads;
      // 预注册线程数量和预期客户端数量
      const int thread_count = config.effective_thread_count();
      session_manager.pre_register_threads(static_cast<size_t>(thread_count),
                                           config.server.max_connections);

      LOG_INFO("Session manager initialized for {} threads, {} max clients", thread_count,
               config.server.max_connections);

      mqtt::ServerConfig server_config = config.server;
      server_config.thread_count = thread_count;
      MQTTServer server(server_config, config.memory, mqtt::ProtocolLimits::from_config(config));
      server.set_auth_manager(auth_manager.get());

      LOG_INFO("Starting MQTT server on {}:{}", config.server.bind_address, config.server.port);

      if (MQ_FAIL(server.start())) {
        LOG_ERROR("Failed to start MQTT server, error code: {}", ret);
        ret = 1;
      } else {
        if (thread_count > 1) {
          for (int i = 0; i < thread_count; i++) {
            threads.push_back(std::thread([&] {
              // 每个工作线程启动时注册到会话管理器
              std::thread::id thread_id = std::this_thread::get_id();
              mqtt::ThreadLocalSessionManager* local_manager =
                  session_manager.register_thread_manager(thread_id);

              if (local_manager) {
                LOG_INFO("MQTT server thread started, session manager registered for thread: {}",
                         std::hash<std::thread::id>{}(thread_id));
              } else {
                LOG_ERROR("Failed to register session manager for thread: {}",
                          std::hash<std::thread::id>{}(thread_id));
              }

              server.run();
              LOG_INFO("MQTT server thread stopped");
            }));
          }

          // 等待所有线程注册完成，然后切换到运行模式
          std::this_thread::sleep_for(std::chrono::milliseconds(100));  // 给线程注册一些时间
          session_manager.finalize_thread_registration();
          LOG_INFO("All threads registered, session manager switched to running mode");

        } else {
          // 单线程模式也需要注册
          std::thread::id thread_id = std::this_thread::get_id();
          mqtt::ThreadLocalSessionManager* local_manager =
              session_manager.register_thread_manager(thread_id);

          if (local_manager) {
            LOG_INFO("Single thread session manager registered for thread: {}",
                     std::hash<std::thread::id>{}(thread_id));
          } else {
            LOG_ERROR("Failed to register session manager for single thread: {}",
                      std::hash<std::thread::id>{}(thread_id));
          }

          session_manager.finalize_thread_registration();
          LOG_INFO("Single thread mode, session manager switched to running mode");
        }

        // 启动进程监控器
        std::unique_ptr<mqtt::ProcessMonitor> process_monitor;
        if (config.monitoring.enabled) {
          process_monitor.reset(
              new mqtt::ProcessMonitor(&session_manager, config.monitoring.interval_seconds));
          process_monitor->set_verbose_output(config.monitoring.verbose_output);

          // 如果配置了JSON输出文件，则设置
          if (!config.monitoring.json_output_file.empty()) {
            process_monitor->set_json_output_file(config.monitoring.json_output_file);
          }

          int monitor_result = process_monitor->start();
          if (monitor_result == MQ_SUCCESS) {
            LOG_INFO("Process monitor started successfully with {}s interval",
                     config.monitoring.interval_seconds);
            if (!config.monitoring.json_output_file.empty()) {
              LOG_INFO("JSON status output enabled to file: {}",
                       config.monitoring.json_output_file);
            }
          } else {
            LOG_ERROR("Failed to start process monitor: {}", monitor_result);
          }
        } else {
          LOG_INFO("Process monitor disabled by configuration");
        }

        if (thread_count == 1) {
          server.run();
        }

        for (auto& thread : threads) {
          thread.join();
        }
        server.stop();

        LOG_INFO("MQTT server thread stopped");
      }
    }
  }
  return ret;
}

bool file_exists(const std::string& filename)
{
  std::ifstream file(filename);
  return file.good();
}

void print_usage(const char* program)
{
  std::cout << "用法: " << program << " [选项] <配置文件>\n"
            << "选项:\n"
            << "  -h, --help     显示帮助信息\n"
            << "  -v, --version  显示版本信息\n";
}

int main(int argc, char* argv[])
{
  if (argc < 2) {
    print_usage(argv[0]);
    return 1;
  }

  // 解析命令行参数
  for (int i = 1; i < argc; i++) {
    std::string arg = argv[i];
    if (arg == "-h" || arg == "--help") {
      print_usage(argv[0]);
      return 0;
    } else if (arg == "-v" || arg == "--version") {
      std::cout << get_version_string() << std::endl;
      return 0;
    }
  }

  // 默认配置
  std::string config_file = "mqtts.yaml";
  std::string override_ip;
  int override_port = -1;

  // 解析命令行参数
  int opt;
  while ((opt = getopt(argc, argv, "c:i:p:h")) != -1) {
    switch (opt) {
      case 'c':
        config_file = optarg;
        break;
      case 'i':
        override_ip = optarg;
        break;
      case 'p':
        override_port = atoi(optarg);
        break;
      case 'h':
        print_usage(argv[0]);
        return 0;
      default:
        print_usage(argv[0]);
        return 1;
    }
  }

  // 加载配置文件
  mqtt::ConfigManager config_manager;

  // 检查配置文件是否存在
  if (!file_exists(config_file)) {
    LOG_ERROR("配置文件不存在: {}", config_file);
    LOG_ERROR("请创建配置文件或使用命令行参数指定服务器参数");
    return 1;
  }

  // 加载配置文件
  int ret = config_manager.load_from_file(config_file);
  if (ret != 0) {
    LOG_ERROR("加载配置文件失败: {}", config_file);
    return 1;
  }

  // 获取配置
  mqtt::Config config = config_manager.get_config();

  // 配置日志系统
  int log_ret = SingletonLogger::instance().configure(config.log);
  if (log_ret != 0) {
    std::cerr << "日志系统配置失败" << std::endl;
    return 1;
  }

  // 应用命令行覆盖
  if (!override_ip.empty()) {
    config.server.bind_address = override_ip;
    LOG_INFO("使用命令行覆盖绑定地址: {}", override_ip);
  }

  if (override_port > 0) {
    config.server.port = static_cast<uint16_t>(override_port);
    LOG_INFO("使用命令行覆盖监听端口: {}", override_port);
  }

  // 显示当前配置
  LOG_INFO("配置加载完成:");
  LOG_INFO("  服务器地址: {}", config.server.bind_address);
  LOG_INFO("  监听端口: {}", config.server.port);
  LOG_INFO("  最大连接数: {}", config.server.max_connections);
  LOG_INFO("  线程数: {}", config.effective_thread_count());
  LOG_INFO("  最大包大小: {} bytes", config.mqtt.max_packet_size);
  LOG_INFO("  保活上限: {} seconds", config.mqtt.keep_alive_max);
  LOG_INFO("  CONNECT 超时: {} seconds", config.mqtt.connect_timeout_seconds);
  LOG_INFO("  允许 MQTT 3.x: {}", config.mqtt.allow_mqtt3x ? "true" : "false");
  LOG_INFO("  客户端内存大小: {} MB", config.memory.client_max_size / (1024 * 1024));

  int server_result = run_mqtt_server(config);

  LOG_INFO("MQTT服务器已停止");
  return server_result;
}
