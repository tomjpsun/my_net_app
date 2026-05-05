cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(my_net_app)

# 直接引用 zephyr sample 的 src，不 copy
target_sources(app PRIVATE
    $ENV{ZEPHYR_BASE}/samples/net/dhcpv4_client/src/main.c
)
