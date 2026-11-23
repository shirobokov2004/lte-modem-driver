# LteModem — драйвер LTE-модуля Neoway N723-EA (standalone Asio, UART + RNDIS).
# Целевая платформа: Raspberry Pi OS / Linux. Собирается отдельно от eboat:
#   cmake -B build -S lte_modem && cmake --build lte_modem/build
# либо из корневого проекта: add_subdirectory(lte_modem)

cmake_minimum_required(VERSION 3.16)
project(lte_modem_driver LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

# Standalone Asio — header-only.
# Установка на Raspberry Pi OS / Debian: sudo apt install libasio-dev
find_path(ASIO_INCLUDE_DIR asio.hpp)
if (NOT ASIO_INCLUDE_DIR)
    message(FATAL_ERROR
        "asio.hpp not found. Install standalone Asio: sudo apt install libasio-dev")
endif()

add_library(lte_modem STATIC src/lte_modem.cpp)
target_include_directories(lte_modem PUBLIC include ${ASIO_INCLUDE_DIR})
target_compile_definitions(lte_modem PUBLIC ASIO_STANDALONE)
target_link_libraries(lte_modem PUBLIC Threads::Threads)

# Демо для Raspberry Pi: ./lte_demo [uart_device] [apn]
add_executable(lte_demo src/lte_demo.cpp)
target_link_libraries(lte_demo PRIVATE lte_modem)

# Тест без железа через псевдотерминал (только Linux)
if (UNIX AND NOT APPLE)
    enable_testing()
    add_executable(fake_modem_test test/fake_modem_test.cpp)
    target_link_libraries(fake_modem_test PRIVATE lte_modem)
    add_test(NAME fake_modem COMMAND fake_modem_test)
endif()
