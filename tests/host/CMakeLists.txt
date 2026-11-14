foreach(name proto config state sim jtok http sovd)
    add_executable(test_${name} test_${name}.c)
    target_link_libraries(test_${name} PRIVATE ecu_common)
    add_test(NAME ${name} COMMAND test_${name})
endforeach()

target_link_libraries(test_http PRIVATE sovd_core)
target_link_libraries(test_sovd PRIVATE sovd_core)

foreach(name ota_pkg ota_engine)
    add_executable(test_${name} test_${name}.c)
    target_link_libraries(test_${name} PRIVATE ota_lib fleet_sim)
    add_test(NAME ${name} COMMAND test_${name})
endforeach()

foreach(t test_config test_ota_engine)
    target_compile_definitions(${t} PRIVATE ECU_CONFIG_DIR="${CMAKE_SOURCE_DIR}/qnx-target/config")
endforeach()

find_package(Threads REQUIRED)
target_link_libraries(test_state PRIVATE Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(test_state PRIVATE rt)
endif()

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    # The JSON served by /dev/ecu/<app> must be valid JSON.
    add_test(NAME json_valid
             COMMAND sh -c "$<TARGET_FILE:test_proto> --dump-json | ${Python3_EXECUTABLE} -m json.tool")
    # Gateway end-to-end over real sockets with the simulation backend.
    add_test(NAME gateway_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_gateway.py
                     $<TARGET_FILE:sovd-gateway-sim> ${CMAKE_SOURCE_DIR}/host/dashboard
                     $<TARGET_FILE:ota-pack>)
endif()
