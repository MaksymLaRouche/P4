cmake_minimum_required(VERSION 4.4)
project(P4 C)

set(CMAKE_C_STANDARD 99)

add_executable(P4 main.c
        nfsd.c
        nfsd.h
        test_files/test_client.c
)
