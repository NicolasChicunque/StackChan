cmake_minimum_required(VERSION 3.16)

project(stackchan_firmware_tests LANGUAGES C CXX)

enable_testing()

# ------------------------------------------------------------------------------
# Host Motion Math Tests
# ------------------------------------------------------------------------------
add_executable(motion_math_test
    motion_math_test.cpp
    ../main/stackchan/motion/motion_math.cpp
)

target_include_directories(motion_math_test PRIVATE
    ../main
)

target_compile_features(motion_math_test PRIVATE cxx_std_20)
if(MSVC)
    target_compile_definitions(motion_math_test PRIVATE _USE_MATH_DEFINES)
endif()

add_test(NAME motion_math_test COMMAND $<TARGET_FILE:motion_math_test>)

# ------------------------------------------------------------------------------
# Host ConfigRegistry, SafeNvs & SdStorageService Tests (with in-memory NVS)
# ------------------------------------------------------------------------------
set(CJSON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../managed_components/espressif__cjson/cJSON")
if(NOT EXISTS "${CJSON_DIR}/cJSON.c" AND DEFINED ENV{IDF_PATH})
    set(CJSON_DIR "$ENV{IDF_PATH}/components/json/cJSON")
endif()
if(NOT EXISTS "${CJSON_DIR}/cJSON.c")
    message(FATAL_ERROR "cJSON.c not found in managed_components or IDF_PATH")
endif()

add_library(host_cjson STATIC "${CJSON_DIR}/cJSON.c")
target_include_directories(host_cjson PUBLIC "${CJSON_DIR}")

add_executable(config_registry_test
    config_registry_test.cpp
    ../main/hal/config/safe_nvs.cpp
    ../main/hal/config/config_registry.cpp
    ../main/hal/storage/sd_storage_service.cpp
)

target_include_directories(config_registry_test PRIVATE
    ../main
    "${CJSON_DIR}"
)

target_compile_definitions(config_registry_test PRIVATE
    STACKCHAN_HOST_TEST=1
)

target_link_libraries(config_registry_test PRIVATE host_cjson)
target_compile_features(config_registry_test PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(config_registry_test PRIVATE /utf-8 /EHsc)
endif()

add_test(NAME config_registry_test COMMAND $<TARGET_FILE:config_registry_test>)
