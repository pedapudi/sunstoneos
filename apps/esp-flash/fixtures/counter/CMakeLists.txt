# A minimal ESP32-S3 program for testing esp-flash with a program other than mimus: it prints a counter on the
# USB-Serial-JTAG console and uses its own partition layout (partitions.csv).
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(espflash-counter)
