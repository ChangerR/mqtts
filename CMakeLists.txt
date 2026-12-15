cmake_minimum_required(VERSION 3.22)

project(mqtts)

# 获取Git信息
find_package(Git REQUIRED)
execute_process(
	COMMAND ${GIT_EXECUTABLE} describe --tags --always
	WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
	ERROR_QUIET
	OUTPUT_VARIABLE GIT_TAG
	OUTPUT_STRIP_TRAILING_WHITESPACE
)
execute_process(
	COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
	WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
	ERROR_QUIET
	OUTPUT_VARIABLE GIT_HASH
	OUTPUT_STRIP_TRAILING_WHITESPACE
)

if(NOT GIT_TAG)
    set(GIT_TAG "source-build")
endif()
if(NOT GIT_HASH)
    set(GIT_HASH "unknown")
endif()

# 获取构建时间
string(TIMESTAMP BUILD_TIME "%Y-%m-%d %H:%M:%S")

# 配置版本头文件
configure_file(
	${CMAKE_SOURCE_DIR}/src/version.h.in
	${CMAKE_BINARY_DIR}/generated/version.h
	@ONLY
)

# 添加生成的头文件目录
include_directories(${CMAKE_BINARY_DIR}/generated)

# Enable compilation database for ccls
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 设置静态链接
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build shared libraries" FORCE)

# 设置编译器标志，包含调试信息
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 设置调试信息标志
set(CMAKE_CXX_FLAGS_DEBUG "-g -O0 -DDEBUG")
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-g -O2 -DNDEBUG")
set(CMAKE_C_FLAGS_DEBUG "-g -O0 -DDEBUG")
set(CMAKE_C_FLAGS_RELWITHDEBINFO "-g -O2 -DNDEBUG")

# 如果没有指定构建类型，默认使用RelWithDebInfo（包含调试信息的优化版本）
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Choose the type of build" FORCE)
endif()

if ("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
	set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -g -std=gnu++11")
elseif ("${CMAKE_CXX_COMPILER_ID}" STREQUAL "Clang")
	set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -g -std=c++11")
endif()

set(THIRD_PART_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd")
set(MQTTS_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src")
set(MQTTS_INCLUDE_DIRS
    "${MQTTS_SRC_DIR}"
    "${MQTTS_SRC_DIR}/app"
    "${MQTTS_SRC_DIR}/auth"
    "${MQTTS_SRC_DIR}/common"
    "${MQTTS_SRC_DIR}/core"
    "${MQTTS_SRC_DIR}/events"
    "${MQTTS_SRC_DIR}/forwarding"
    "${MQTTS_SRC_DIR}/http"
    "${MQTTS_SRC_DIR}/memory"
    "${MQTTS_SRC_DIR}/protocol"
    "${MQTTS_SRC_DIR}/router"
    "${MQTTS_SRC_DIR}/runtime"
    "${MQTTS_SRC_DIR}/session"
    "${MQTTS_SRC_DIR}/topic"
    "${MQTTS_SRC_DIR}/utils"
    "${MQTTS_SRC_DIR}/websocket"
)
include_directories(
	"${THIRD_PART_DIR}/spdlog/include"
	"${THIRD_PART_DIR}/libco"
	"${THIRD_PART_DIR}/gperftools/src"
    "${CMAKE_CURRENT_BINARY_DIR}"
    ${MQTTS_INCLUDE_DIRS}
)

# Build only tcmalloc
set(GPERFTOOLS_BUILD_HEAP_PROFILER OFF CACHE BOOL "Build heap profiler")
set(GPERFTOOLS_BUILD_HEAP_CHECKER OFF CACHE BOOL "Build heap checker")
set(GPERFTOOLS_BUILD_CPU_PROFILER OFF CACHE BOOL "Build CPU profiler")
set(GPERFTOOLS_BUILD_STATIC ON CACHE BOOL "Build static libraries")
set(GPERFTOOLS_BUILD_SHARED OFF CACHE BOOL "Build shared libraries")
set(GPERFTOOLS_BUILD_TCMALLOC ON CACHE BOOL "Build tcmalloc")
set(GPERFTOOLS_BUILD_TCMALLOC_MINIMAL ON CACHE BOOL "Build tcmalloc minimal")
set(gperftools_build_minimal ON CACHE BOOL "Build gperftools minimal")
set(GPERFTOOLS_BUILD_TESTING OFF CACHE BOOL "Build gperftools testing")
add_subdirectory(3rd/gperftools)
add_subdirectory(3rd EXCLUDE_FROM_ALL)

# 查找认证相关依赖
find_package(PkgConfig REQUIRED)
find_package(Protobuf REQUIRED)
pkg_check_modules(GRPC REQUIRED IMPORTED_TARGET grpc++)
find_program(GRPC_CPP_PLUGIN grpc_cpp_plugin REQUIRED)
set(AUTHZ_PROTO "${CMAKE_CURRENT_SOURCE_DIR}/modules/authz/proto/authorization.proto")
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/authorization.pb.cc" "${CMAKE_CURRENT_BINARY_DIR}/authorization.pb.h"
           "${CMAKE_CURRENT_BINARY_DIR}/authorization.grpc.pb.cc" "${CMAKE_CURRENT_BINARY_DIR}/authorization.grpc.pb.h"
    COMMAND protobuf::protoc --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/modules/authz/proto
            --cpp_out=${CMAKE_CURRENT_BINARY_DIR} --grpc_out=${CMAKE_CURRENT_BINARY_DIR}
            --plugin=protoc-gen-grpc=${GRPC_CPP_PLUGIN} ${AUTHZ_PROTO}
    DEPENDS ${AUTHZ_PROTO}
    VERBATIM
)
add_library(mqtt_authz_proto STATIC "${CMAKE_CURRENT_BINARY_DIR}/authorization.pb.cc" "${CMAKE_CURRENT_BINARY_DIR}/authorization.grpc.pb.cc")
target_compile_features(mqtt_authz_proto PUBLIC cxx_std_17)
target_include_directories(mqtt_authz_proto PUBLIC "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(mqtt_authz_proto PUBLIC protobuf::libprotobuf PkgConfig::GRPC)

protobuf_generate_cpp(MQTT_ROUTER_PROTO_SRCS MQTT_ROUTER_PROTO_HDRS src/router/mqtt_router.proto)
protobuf_generate_cpp(MQTT_FORWARDING_PROTO_SRCS MQTT_FORWARDING_PROTO_HDRS src/forwarding/mqtt_forwarding.proto)

add_library(mqtt_runtime STATIC
    src/runtime/libco_runtime.cpp
    src/runtime/mqtt_event_notifier.cpp
)

target_include_directories(mqtt_runtime PUBLIC
    ${MQTTS_INCLUDE_DIRS}
    ${THIRD_PART_DIR}/libco
)

# libco resolves the syscalls it interposes through dlsym, so consumers of the
# runtime facade need the dynamic loader library as well.
target_link_libraries(mqtt_runtime PUBLIC colib_static pthread ${CMAKE_DL_LIBS})

add_library(mqtt_proto STATIC
    ${MQTT_ROUTER_PROTO_SRCS}
    ${MQTT_FORWARDING_PROTO_SRCS}
)

target_link_libraries(mqtt_proto PUBLIC protobuf::libprotobuf)
target_include_directories(mqtt_proto PUBLIC
    "${CMAKE_CURRENT_BINARY_DIR}"
    ${MQTTS_INCLUDE_DIRS}
)

# 添加mqtt_parser库
add_library(mqtt_parser STATIC
    src/protocol/mqtt_parser.cpp
    src/protocol/mqtt_will.cpp
    src/memory/mqtt_allocator.cpp
    src/common/mqtt_string_utils.cpp
    src/common/logger.cpp
    src/common/mqtt_buffer.cpp
    src/common/mqtt_config.cpp
    src/session/mqtt_durable_store.cpp
    src/session/mqtt_append_log.cpp
    src/session/mqtt_session_manager_v2.cpp
    src/session/mqtt_retain_store.cpp
	src/session/mqtt_session_info.cpp
    src/topic/mqtt_topic_tree.cpp
	src/session/mqtt_send_worker_pool.cpp
	src/session/mqtt_process_monitor.cpp
	src/events/mqtt_event_types.cpp
	src/events/mqtt_event_forwarding_queue.cpp
	src/events/mqtt_event_rpc_client.cpp
	src/events/mqtt_event_forwarding_service.cpp
    src/forwarding/forwarding_connection_pool.cpp
    src/forwarding/mqtt_forwarding_rpc_client.cpp
    src/forwarding/mqtt_forwarding_service.cpp
	src/websocket/websocket_frame.cpp
	src/websocket/websocket_protocol_handler.cpp
	src/websocket/websocket_mqtt_bridge.cpp
	src/websocket/websocket_handler_adapter.cpp
	src/http/http_message.cpp
	src/http/http_parser.cpp
)

# 添加mqtt_router库
add_library(mqtt_router STATIC
    src/router/mqtt_router_service.cpp
    src/router/mqtt_router_rpc_client.cpp
    src/router/router_auth_store.cpp
    src/router/router_node_registry.cpp
    src/core/mqtt_socket.cpp
    src/memory/mqtt_allocator.cpp
    src/common/mqtt_string_utils.cpp
    src/common/logger.cpp
    src/common/mqtt_buffer.cpp
    src/topic/mqtt_topic_tree.cpp
)

target_link_libraries(mqtt_parser mqtt_runtime)
target_link_libraries(mqtt_parser mqtt_proto)

target_link_libraries(mqtt_router mqtt_runtime)
target_link_libraries(mqtt_router mqtt_proto)

# 添加mqtt_auth库
add_executable(mqtts-store-import src/app/mqtts_store_import.cpp src/common/logger.cpp)
target_link_libraries(mqtts-store-import mqtt_parser mqtt_runtime tcmalloc_minimal pthread dl)

add_library(mqtt_auth STATIC
    src/auth/mqtt_auth_remote.cpp
    src/auth/mqtt_auth_factory.cpp
    src/auth/mqtt_auth_manager.cpp
    src/auth/mqtt_auth_sqlite.cpp
    src/auth/mqtt_auth_redis.cpp
    src/memory/mqtt_allocator.cpp
    src/common/mqtt_string_utils.cpp
    src/common/logger.cpp
    src/common/mqtt_buffer.cpp
)

target_link_libraries(mqtt_auth mqtt_authz_proto)

# 查找SQLite3 (可选)
find_package(SQLite3 QUIET)

# 查找hiredis (Redis client, 可选)
pkg_check_modules(HIREDIS hiredis)

# 查找OpenSSL (用于密码哈希, 可选)
find_package(OpenSSL QUIET)

# mqtt_auth 需要链接相关依赖
if(SQLite3_FOUND)
    target_link_libraries(mqtt_auth SQLite::SQLite3)
    target_compile_definitions(mqtt_auth PRIVATE HAVE_SQLITE3)
endif()

if(HIREDIS_FOUND)
    target_link_libraries(mqtt_auth ${HIREDIS_LINK_LIBRARIES})
    target_include_directories(mqtt_auth PUBLIC ${HIREDIS_INCLUDE_DIRS})
    target_compile_definitions(mqtt_auth PRIVATE HAVE_HIREDIS)
endif()

if(OpenSSL_FOUND)
    target_link_libraries(mqtt_auth OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(mqtt_auth PRIVATE HAVE_OPENSSL)
endif()

target_link_libraries(mqtt_auth mqtt_runtime)
find_package(CURL REQUIRED)
find_package(nlohmann_json REQUIRED)
target_link_libraries(mqtt_auth CURL::libcurl nlohmann_json::nlohmann_json)
target_link_libraries(mqtt_parser mqtt_auth)

# 查找yaml-cpp库的静态版本
pkg_check_modules(YAML_CPP REQUIRED IMPORTED_TARGET yaml-cpp)
foreach(target mqtt_parser mqtt_router mqtt_auth)
    target_link_directories(${target} PUBLIC ${YAML_CPP_LIBRARY_DIRS})
endforeach()

pkg_search_module(LLHTTP REQUIRED llhttp libllhttp)

target_include_directories(mqtt_parser PUBLIC
    ${MQTTS_INCLUDE_DIRS}
    ${YAML_CPP_INCLUDE_DIRS}
    ${LLHTTP_INCLUDE_DIRS}
)

# 使用yaml-cpp的静态库
target_link_libraries(mqtt_parser
    -Wl,-Bstatic
    ${YAML_CPP_STATIC_LIBRARIES}
    -Wl,-Bdynamic
    OpenSSL::SSL
    OpenSSL::Crypto
    ${LLHTTP_LINK_LIBRARIES}
)

# 添加主程序
add_executable(mqtts 
	src/app/main.cpp 
	src/core/mqtt_socket.cpp 
	src/core/mqtt_server.cpp
	src/core/mqtt_protocol_handler.cpp
	src/common/logger.cpp
)

# 静态链接所有库
target_link_libraries(mqtts 
    mqtt_runtime
    mqtt_parser
    mqtt_router
    mqtt_auth
    tcmalloc_minimal
    pthread 
    dl
)

# 添加路由器服务可执行文件
add_executable(mqtt_router_service src/app/mqtt_router_main.cpp)

# 为mqtt_router可执行文件添加依赖配置
target_include_directories(mqtt_router_service PUBLIC
    ${MQTTS_INCLUDE_DIRS}
    ${YAML_CPP_INCLUDE_DIRS}
)

target_link_libraries(mqtt_router_service 
    mqtt_runtime
    mqtt_router
    tcmalloc_minimal
    pthread 
    dl
    -Wl,-Bstatic
    ${YAML_CPP_STATIC_LIBRARIES}
    -Wl,-Bdynamic
)

# 添加性能分析工具
add_executable(performance_analyzer tools/performance_analyzer.cpp)

target_include_directories(performance_analyzer PUBLIC
    ${MQTTS_INCLUDE_DIRS}
    ${YAML_CPP_INCLUDE_DIRS}
)

target_link_libraries(performance_analyzer 
    mqtt_router
    mqtt_runtime
    tcmalloc_minimal
    pthread 
    dl
    -Wl,-Bstatic
    ${YAML_CPP_STATIC_LIBRARIES}
    -Wl,-Bdynamic
)

# 添加认证管理工具
add_executable(auth_admin tools/auth_admin.cpp)

target_include_directories(auth_admin PUBLIC
    ${MQTTS_INCLUDE_DIRS}
    ${YAML_CPP_INCLUDE_DIRS}
)

target_link_libraries(auth_admin 
    mqtt_auth
    mqtt_runtime
    tcmalloc_minimal
    pthread 
    dl
    -Wl,-Bstatic
    ${YAML_CPP_STATIC_LIBRARIES}
    -Wl,-Bdynamic
)

# 添加WebSocket MQTT集成测试客户端
add_executable(simple_websocket_mqtt_test simple_websocket_mqtt_test.cpp)

target_include_directories(simple_websocket_mqtt_test PUBLIC
    ${MQTTS_INCLUDE_DIRS}
)

# OpenSSL 与 llhttp 由 mqtt_parser 传播过来；在这里重复声明会让链接器把它们排到
# mqtt_parser 的 -Wl,-Bstatic 区间里，从而尝试静态链接只有动态版本的 llhttp。
target_link_libraries(simple_websocket_mqtt_test
    mqtt_parser
    mqtt_runtime
    tcmalloc_minimal
    pthread
    dl
)

# 启用测试
enable_testing()

# 添加测试目录
add_subdirectory(unittest)
