cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(my_net_app)

target_sources(app PRIVATE
    src/main.c
    src/modbus_tcp_client.c
    src/modbus_tcp_slave.c
)