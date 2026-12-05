cmake_minimum_required(VERSION 3.16)
project(ApexNet LANGUAGES CXX)

add_executable(apexnet main.cpp)
target_compile_features(apexnet PRIVATE cxx_std_17)
target_link_libraries(apexnet PRIVATE ws2_32)
