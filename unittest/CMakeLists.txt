cmake_minimum_required(VERSION 3.10)

# 设置C++14标准（Google Test 需要）
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Google Test 头文件路径
set(GTEST_INCLUDE_DIR ${CMAKE_SOURCE_DIR}/3rd/gperftools/vendor/googletest/googletest/include)
set(GTEST_LIB_DIR ${CMAKE_BINARY_DIR}/3rd/gperftools)
set(TEST_INCLUDE_DIRS ${CMAKE_SOURCE_DIR} ${GTEST_INCLUDE_DIR} ${MQTTS_INCLUDE_DIRS})

# 添加测试可执行文件
add_executable(test_connect test_connect.cpp)
add_executable(test_mqtt_allocator test_mqtt_allocator.cpp)
add_executable(test_mqtt_socket_state test_mqtt_socket_state.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp)
target_include_directories(test_mqtt_socket_state PRIVATE ${TEST_INCLUDE_DIRS})
target_link_libraries(test_mqtt_socket_state PRIVATE mqtt_parser mqtt_runtime tcmalloc_minimal gtest pthread dl)
add_test(NAME test_mqtt_socket_state COMMAND test_mqtt_socket_state)
add_executable(test_mqtt_parser test_mqtt_parser.cpp)
add_executable(test_mqtt_frame_packet test_mqtt_frame_packet.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp
    ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)
add_executable(test_mqtt_runtime test_mqtt_runtime.cpp)
add_executable(test_mqtt_event_notifier test_mqtt_event_notifier.cpp)
add_executable(test_mqtt_buffer test_mqtt_buffer.cpp)
add_executable(test_mqtt_topic_tree test_mqtt_topic_tree.cpp)
add_executable(test_mqttv5_protocol test_mqttv5_protocol.cpp)
add_executable(test_publish_serialization test_publish_serialization.cpp)
add_executable(test_debug_serialization test_debug_serialization.cpp)
add_executable(test_mqttv5_client test_mqttv5_client.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_server.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp
    ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)
add_executable(test_send_publish test_send_publish.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp
    ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)
add_executable(test_qos_reply test_qos_reply.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp
    ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)
add_executable(test_debug_properties test_debug_properties.cpp)
add_executable(test_mqtt_protocol_comprehensive test_mqtt_protocol_comprehensive.cpp)
add_executable(test_mqtt_serialization_comprehensive test_mqtt_serialization_comprehensive.cpp)
add_executable(test_mqtt_edge_cases test_mqtt_edge_cases.cpp)
add_executable(test_mqtt_session_manager_optimization test_mqtt_session_manager_optimization.cpp)
add_executable(test_mqtt_session_manager_memory test_mqtt_session_manager_memory.cpp
    ${CMAKE_SOURCE_DIR}/src/session/mqtt_session_manager_v2.cpp
    ${CMAKE_SOURCE_DIR}/src/memory/mqtt_allocator.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp
    ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)
# 添加认证系统测试
add_executable(test_mqtt_auth_manager test_mqtt_auth_manager.cpp)
# Disable broken auth tests for now - they need significant fixes
# add_executable(test_mqtt_auth_sqlite test_mqtt_auth_sqlite.cpp)
# add_executable(test_mqtt_auth_redis test_mqtt_auth_redis.cpp)

add_executable(test_simple_memory test_simple_memory.cpp
    ${CMAKE_SOURCE_DIR}/src/session/mqtt_session_manager_v2.cpp
    ${CMAKE_SOURCE_DIR}/src/memory/mqtt_allocator.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp
    ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)
add_executable(test_session_manager_allocator test_session_manager_allocator.cpp
    ${CMAKE_SOURCE_DIR}/src/session/mqtt_session_manager_v2.cpp
    ${CMAKE_SOURCE_DIR}/src/memory/mqtt_allocator.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp
    ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)
add_executable(test_session_manager_stress test_session_manager_stress.cpp
    ${CMAKE_SOURCE_DIR}/src/session/mqtt_session_manager_v2.cpp
    ${CMAKE_SOURCE_DIR}/src/memory/mqtt_allocator.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp
    ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)

# 添加转发连接池测试
add_executable(test_mqtt_forwarding_pool test_mqtt_forwarding_pool.cpp)

# 添加路由器测试
add_executable(test_mqtt_router_service test_mqtt_router_service.cpp)
add_executable(test_mqtt_router_rpc_client test_mqtt_router_rpc_client.cpp)
add_executable(test_mqtt_session_manager_router test_mqtt_session_manager_router.cpp
    ${CMAKE_SOURCE_DIR}/src/session/mqtt_session_manager_v2.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp
    ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)

# 添加 WebSocket 测试
add_executable(test_websocket_frame test_websocket_frame.cpp)
add_executable(test_websocket_mqtt_bridge test_websocket_mqtt_bridge.cpp
    ${CMAKE_SOURCE_DIR}/src/common/logger.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp)
add_executable(test_http_parser test_http_parser.cpp)

# 添加头文件搜索路径
target_include_directories(test_connect PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_allocator PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_parser PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_frame_packet PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_runtime PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_event_notifier PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_buffer PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_topic_tree PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqttv5_protocol PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_publish_serialization PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_debug_serialization PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqttv5_client PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
target_include_directories(test_send_publish PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_qos_reply PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_debug_properties PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_protocol_comprehensive PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_serialization_comprehensive PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_edge_cases PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_session_manager_optimization PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_mqtt_session_manager_memory PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
target_include_directories(test_simple_memory PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
target_include_directories(test_session_manager_allocator PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
target_include_directories(test_session_manager_stress PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})

# 认证系统测试的头文件搜索路径
target_include_directories(test_mqtt_auth_manager PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
# target_include_directories(test_mqtt_auth_sqlite PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
# target_include_directories(test_mqtt_auth_redis PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})

# 转发连接池测试的头文件搜索路径
target_include_directories(test_mqtt_forwarding_pool PRIVATE ${TEST_INCLUDE_DIRS})

# 路由器测试的头文件搜索路径
target_include_directories(test_mqtt_router_service PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
target_include_directories(test_mqtt_router_rpc_client PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
target_include_directories(test_mqtt_session_manager_router PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})

# WebSocket 测试的头文件搜索路径
target_include_directories(test_websocket_frame PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_websocket_mqtt_bridge PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
# Both tests check everything with assert(); RelWithDebInfo's NDEBUG would compile the checks out.
target_compile_options(test_websocket_frame PRIVATE -UNDEBUG)
target_compile_options(test_websocket_mqtt_bridge PRIVATE -UNDEBUG)

# 链接必要的库（包括Google Test）
target_link_libraries(test_connect PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_mqtt_allocator PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_mqtt_parser PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_mqtt_frame_packet PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl)
target_link_libraries(test_mqtt_runtime PRIVATE mqtt_runtime tcmalloc_minimal gtest pthread dl)
target_link_libraries(test_mqtt_event_notifier PRIVATE mqtt_runtime tcmalloc_minimal gtest pthread dl)
target_link_libraries(test_mqtt_buffer PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_mqtt_topic_tree PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_mqttv5_protocol PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_publish_serialization PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_debug_serialization PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_mqttv5_client PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
target_link_libraries(test_send_publish PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl)
target_link_libraries(test_qos_reply PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl)
target_link_libraries(test_debug_properties PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_mqtt_protocol_comprehensive PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_mqtt_serialization_comprehensive PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_mqtt_edge_cases PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_mqtt_session_manager_optimization PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_mqtt_session_manager_memory PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
target_link_libraries(test_simple_memory PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
target_link_libraries(test_session_manager_allocator PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
target_link_libraries(test_session_manager_stress PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)

# 认证系统测试的链接库
target_link_libraries(test_mqtt_auth_manager PRIVATE mqtt_auth mqtt_runtime tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
# target_link_libraries(test_mqtt_auth_sqlite PRIVATE mqtt_auth colib_static tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
# target_link_libraries(test_mqtt_auth_redis PRIVATE mqtt_auth colib_static tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)

# 转发连接池测试的链接库
target_link_libraries(test_mqtt_forwarding_pool PRIVATE mqtt_runtime mqtt_parser mqtt_router tcmalloc_minimal gtest pthread dl)

# 路由器测试的链接库
target_link_libraries(test_mqtt_router_service PRIVATE mqtt_runtime mqtt_router tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
target_link_libraries(test_mqtt_router_rpc_client PRIVATE mqtt_runtime mqtt_router tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
target_link_libraries(test_mqtt_session_manager_router PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)

# WebSocket 测试的链接库
target_link_libraries(test_websocket_frame PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
target_link_libraries(test_websocket_mqtt_bridge PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
target_include_directories(test_http_parser PRIVATE ${TEST_INCLUDE_DIRS})
target_link_libraries(test_http_parser PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)

# 启用测试
enable_testing()
add_test(NAME test_mqtt_auth_manager COMMAND test_mqtt_auth_manager)
add_test(NAME test_connect COMMAND test_connect)
add_test(NAME test_mqtt_allocator COMMAND test_mqtt_allocator)
add_test(NAME test_mqtt_parser COMMAND test_mqtt_parser)
add_test(NAME test_mqtt_frame_packet COMMAND test_mqtt_frame_packet)
add_test(NAME test_mqtt_runtime COMMAND test_mqtt_runtime)
add_test(NAME test_mqtt_event_notifier COMMAND test_mqtt_event_notifier)
add_test(NAME test_mqtt_buffer COMMAND test_mqtt_buffer)
add_test(NAME test_mqtt_topic_tree COMMAND test_mqtt_topic_tree)
add_test(NAME test_mqttv5_protocol COMMAND test_mqttv5_protocol)
add_test(NAME test_publish_serialization COMMAND test_publish_serialization)
add_test(NAME test_mqttv5_client COMMAND test_mqttv5_client)
add_test(NAME test_send_publish COMMAND test_send_publish)
add_test(NAME test_qos_reply COMMAND test_qos_reply)
add_test(NAME test_mqtt_protocol_comprehensive COMMAND test_mqtt_protocol_comprehensive)
add_test(NAME test_mqtt_serialization_comprehensive COMMAND test_mqtt_serialization_comprehensive)
add_test(NAME test_mqtt_edge_cases COMMAND test_mqtt_edge_cases)
add_test(NAME test_mqtt_session_manager_optimization COMMAND test_mqtt_session_manager_optimization)
add_test(NAME test_mqtt_session_manager_memory COMMAND test_mqtt_session_manager_memory)
add_test(NAME test_session_manager_allocator COMMAND test_session_manager_allocator)
add_test(NAME test_session_manager_stress COMMAND test_session_manager_stress)

# 添加转发连接池测试
add_test(NAME test_mqtt_forwarding_pool COMMAND test_mqtt_forwarding_pool)

# 添加路由器测试
add_test(NAME test_mqtt_router_service COMMAND test_mqtt_router_service)
add_test(NAME test_mqtt_router_rpc_client COMMAND test_mqtt_router_rpc_client)
add_test(NAME test_mqtt_session_manager_router COMMAND test_mqtt_session_manager_router)

# 添加 WebSocket 测试
add_test(NAME test_websocket_frame COMMAND test_websocket_frame)
add_test(NAME test_websocket_mqtt_bridge COMMAND test_websocket_mqtt_bridge)
add_test(NAME test_http_parser COMMAND test_http_parser)

add_executable(test_mqtt_retain_store test_mqtt_retain_store.cpp)
target_include_directories(test_mqtt_retain_store PRIVATE ${TEST_INCLUDE_DIRS})
target_link_libraries(test_mqtt_retain_store PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
add_test(NAME test_mqtt_retain_store COMMAND test_mqtt_retain_store)

add_executable(test_mqtt_topic_alias test_mqtt_topic_alias.cpp)
target_include_directories(test_mqtt_topic_alias PRIVATE ${TEST_INCLUDE_DIRS})
target_link_libraries(test_mqtt_topic_alias PRIVATE mqtt_parser tcmalloc_minimal gtest pthread)
add_test(NAME test_mqtt_topic_alias COMMAND test_mqtt_topic_alias)

add_executable(test_mqtt_will test_mqtt_will.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp)
target_include_directories(test_mqtt_will PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
target_link_libraries(test_mqtt_will PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
add_test(NAME test_mqtt_will COMMAND test_mqtt_will)

add_executable(test_phase0_baseline test_phase0_baseline.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_protocol_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/core/mqtt_socket.cpp)
target_include_directories(test_phase0_baseline PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
target_compile_definitions(test_phase0_baseline PRIVATE MQTTS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_phase0_baseline PRIVATE mqtt_runtime mqtt_parser mqtt_router mqtt_auth tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
add_test(NAME test_phase0_baseline COMMAND test_phase0_baseline)
add_executable(test_mqtt_logger test_mqtt_logger.cpp)
target_include_directories(test_mqtt_logger PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
target_link_libraries(test_mqtt_logger PRIVATE mqtt_runtime mqtt_parser tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
add_test(NAME test_mqtt_logger COMMAND test_mqtt_logger)

add_executable(test_mqtt_config test_mqtt_config.cpp)
target_include_directories(test_mqtt_config PRIVATE ${TEST_INCLUDE_DIRS} ${YAML_CPP_INCLUDE_DIRS})
target_link_libraries(test_mqtt_config PRIVATE mqtt_runtime mqtt_parser tcmalloc_minimal gtest pthread dl -Wl,-Bstatic ${YAML_CPP_STATIC_LIBRARIES} -Wl,-Bdynamic)
add_test(NAME test_mqtt_config COMMAND test_mqtt_config)

add_executable(test_phase0_memory_send test_phase0_memory_send.cpp)
target_include_directories(test_phase0_memory_send PRIVATE ${TEST_INCLUDE_DIRS})
target_link_libraries(test_phase0_memory_send PRIVATE mqtt_runtime mqtt_parser tcmalloc_minimal gtest pthread dl)
add_test(NAME test_phase0_memory_send COMMAND test_phase0_memory_send)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME mqtt_protocol_baseline_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/protocol_baseline_integration.py --broker $<TARGET_FILE:mqtts>)
set_tests_properties(mqtt_protocol_baseline_integration PROPERTIES TIMEOUT 300)
add_executable(connect_storm connect_storm.c)
target_link_libraries(connect_storm PRIVATE pthread)
add_test(NAME mqtt_accept_distribution_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/accept_distribution_integration.py --broker $<TARGET_FILE:mqtts> --storm $<TARGET_FILE:connect_storm>)
set_tests_properties(mqtt_accept_distribution_integration PROPERTIES TIMEOUT 120)
add_test(NAME mqtt_connection_lifecycle_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/connection_lifecycle_integration.py --broker $<TARGET_FILE:mqtts>)
set_tests_properties(mqtt_connection_lifecycle_integration PROPERTIES TIMEOUT 180)
add_test(NAME mqtt_memory_send_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/memory_send_integration.py --broker $<TARGET_FILE:mqtts>)
set_tests_properties(mqtt_memory_send_integration PROPERTIES TIMEOUT 120)
add_test(NAME mqtt_qos_ack_semantics_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/qos_ack_semantics_integration.py --broker $<TARGET_FILE:mqtts>)
set_tests_properties(mqtt_qos_ack_semantics_integration PROPERTIES TIMEOUT 120)
add_executable(multi_pub_qos1_flood multi_pub_qos1_flood.c)
target_link_libraries(multi_pub_qos1_flood PRIVATE pthread)
add_test(NAME mqtt_overload_backpressure_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/overload_backpressure_integration.py --broker $<TARGET_FILE:mqtts> --flood $<TARGET_FILE:multi_pub_qos1_flood>)
set_tests_properties(mqtt_overload_backpressure_integration PROPERTIES TIMEOUT 180)
add_test(NAME mqtt_multi_pub_qos1_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/multi_pub_qos1_integration.py --broker $<TARGET_FILE:mqtts> --flood $<TARGET_FILE:multi_pub_qos1_flood>)
set_tests_properties(mqtt_multi_pub_qos1_integration PROPERTIES TIMEOUT 30)
add_executable(test_mqtt_auth_grpc test_mqtt_auth_grpc.cpp)
target_link_libraries(test_mqtt_auth_grpc PRIVATE mqtt_auth mqtt_runtime tcmalloc_minimal pthread dl)
add_test(NAME test_mqtt_auth_grpc COMMAND test_mqtt_auth_grpc)
add_test(NAME mqtt_http_auth_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/http_auth_integration.py --broker $<TARGET_FILE:mqtts>)
set_tests_properties(mqtt_http_auth_integration PROPERTIES TIMEOUT 60)
add_test(NAME mqtt_http_auth_cache_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/http_auth_cache_integration.py --broker $<TARGET_FILE:mqtts> --messages 10000 --report ${CMAKE_CURRENT_BINARY_DIR}/mqtt-http-cache-report.json)
set_tests_properties(mqtt_http_auth_cache_integration PROPERTIES TIMEOUT 90)
add_test(NAME mqtt_http_auth_concurrency COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/http_auth_concurrency.py --broker $<TARGET_FILE:mqtts> --payload-bytes 4096 --report ${CMAKE_CURRENT_BINARY_DIR}/mqtt-http-concurrency-report.json)
set_tests_properties(mqtt_http_auth_concurrency PROPERTIES TIMEOUT 90)

add_executable(test_mqtt_durable_store test_mqtt_durable_store.cpp ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)
# RelWithDebInfo defines NDEBUG. This test creates its journal and drives the
# store from inside assert(), so those calls must still be compiled in.
target_compile_options(test_mqtt_durable_store PRIVATE -UNDEBUG)
target_include_directories(test_mqtt_durable_store PRIVATE ${TEST_INCLUDE_DIRS})
target_link_libraries(test_mqtt_durable_store PRIVATE mqtt_parser mqtt_runtime tcmalloc_minimal pthread dl)
add_test(NAME test_mqtt_durable_store COMMAND test_mqtt_durable_store)
add_executable(test_mqtt_partition_journal test_mqtt_partition_journal.cpp ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)
# Same as test_mqtt_durable_store: mkdtemp and the checks live inside assert().
target_compile_options(test_mqtt_partition_journal PRIVATE -UNDEBUG)
target_include_directories(test_mqtt_partition_journal PRIVATE ${TEST_INCLUDE_DIRS})
target_compile_features(test_mqtt_partition_journal PRIVATE cxx_std_17)
target_link_libraries(test_mqtt_partition_journal PRIVATE mqtt_parser mqtt_runtime tcmalloc_minimal pthread dl)
add_test(NAME test_mqtt_partition_journal COMMAND test_mqtt_partition_journal)
add_test(NAME mqtt_journal_migration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/journal_migration.py --broker $<TARGET_FILE:mqtts> --importer $<TARGET_FILE:mqtts-store-import>)
add_library(mqtt_journal_fault SHARED journal_fault.c)
add_test(NAME mqtt_durable_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/durable_integration.py --broker $<TARGET_FILE:mqtts> --fault-library $<TARGET_FILE:mqtt_journal_fault>)
set_tests_properties(mqtt_durable_integration PROPERTIES TIMEOUT 90)
add_test(NAME mqtt_durable_review_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/durable_review_integration.py --broker $<TARGET_FILE:mqtts> --fault-library $<TARGET_FILE:mqtt_journal_fault>)
set_tests_properties(mqtt_durable_review_integration PROPERTIES TIMEOUT 90)
add_test(NAME mqtt_retain_replay_lock COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/retain_replay_lock.py --broker $<TARGET_FILE:mqtts>)
set_tests_properties(mqtt_retain_replay_lock PROPERTIES TIMEOUT 60)
add_test(NAME mqtt_latency_floor_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/latency_floor_integration.py --broker $<TARGET_FILE:mqtts>)
set_tests_properties(mqtt_latency_floor_integration PROPERTIES TIMEOUT 120)

set_property(TARGET test_send_publish PROPERTY CXX_STANDARD 17)
