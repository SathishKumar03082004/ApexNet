cmake_minimum_required(VERSION 3.16)
project(ApexNet LANGUAGES CXX)

add_executable(apexnet main.cpp)
target_compile_features(apexnet PRIVATE cxx_std_17)
target_link_libraries(apexnet PRIVATE ws2_32 bcrypt)

include(CTest)
if(BUILD_TESTING)
    add_executable(apexnet_transport_test transport_test.cpp)
    target_compile_features(apexnet_transport_test PRIVATE cxx_std_17)
    target_link_libraries(apexnet_transport_test PRIVATE bcrypt)
    add_test(NAME apexnet_transport COMMAND apexnet_transport_test)
endif()
