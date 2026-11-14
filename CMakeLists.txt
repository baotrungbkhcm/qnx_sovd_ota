cmake_minimum_required(VERSION 3.16)
project(qnx_sovd_ota VERSION 0.3.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

set(ECU_VERSION       "1.0.0" CACHE STRING "Version string of the regular ecu-worker build")
set(ECU_UPDATE_VERSION "1.1.0" CACHE STRING "Version string of the healthy update worker build (ecu-worker-v2)")
set(ECU_FAULT_VERSION "1.1.0" CACHE STRING "Version string of the fault-injection worker builds")
set(SOVD_GATEWAY_VERSION ${PROJECT_VERSION})

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|QCC")
    # Implicit declarations are errors: this is how MISRA C:2012 Rule 17.3 is enforced (docs/misra.md).
    add_compile_options(-Wall -Wextra -Wshadow -Wformat=2 -Werror=implicit-function-declaration)
endif()

set(TARGET_DIR ${CMAKE_CURRENT_SOURCE_DIR}/qnx-target)

# MISRA C:2012 Mandatory/Required check of the production code (needs cppcheck, see docs/misra.md).
add_custom_target(misra
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/misra-check.sh
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    USES_TERMINAL)

# Portable code: built for QNX and for the host (unit tests).
add_library(ecu_common STATIC
    ${TARGET_DIR}/common/ecu_config.c
    ${TARGET_DIR}/common/ecu_proto.c
    ${TARGET_DIR}/common/ecu_sim.c
    ${TARGET_DIR}/common/ecu_sort.c
    ${TARGET_DIR}/common/ecu_state.c
    ${TARGET_DIR}/common/jtok.c
    ${TARGET_DIR}/common/sbuf.c
)
target_include_directories(ecu_common PUBLIC ${TARGET_DIR}/include ${TARGET_DIR}/common)
target_link_libraries(ecu_common PUBLIC m)

# SOVD gateway core: HTTP server, SOVD resource model, fault store, monitor.
set(GW_DIR ${TARGET_DIR}/sovd-gateway)
add_library(sovd_core STATIC
    ${GW_DIR}/fault_store.c
    ${GW_DIR}/http.c
    ${GW_DIR}/ratelimit.c
    ${GW_DIR}/sovd_api.c
    ${GW_DIR}/sovd_monitor.c
)
target_include_directories(sovd_core PUBLIC ${GW_DIR})
target_link_libraries(sovd_core PUBLIC ecu_common)
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    target_link_libraries(sovd_core PUBLIC socket)
endif()

# Vendored Monocypher (Ed25519 + SHA-512), compiled without our warning flags.
set(MC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher)
add_library(monocypher STATIC ${MC_DIR}/monocypher.c ${MC_DIR}/monocypher-ed25519.c)
target_include_directories(monocypher PUBLIC ${MC_DIR})
target_compile_options(monocypher PRIVATE -w)

# OTA core logic: package format, persistent store, state machine (portable).
set(OTA_DIR ${TARGET_DIR}/ota-core)
add_library(ota_lib STATIC
    ${OTA_DIR}/ota_engine.c
    ${OTA_DIR}/ota_pkg.c
    ${OTA_DIR}/ota_store.c
)
target_include_directories(ota_lib PUBLIC ${OTA_DIR})
target_link_libraries(ota_lib PUBLIC ecu_common monocypher)

if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    # Target libraries live in $QNX_TARGET/<arch>/{lib,usr/lib}, not under the sysroot's lib/.
    set(QNX_LIB_DIRS $ENV{QNX_TARGET}/${QNX_ARCH}/usr/lib $ENV{QNX_TARGET}/${QNX_ARCH}/lib)

    # High Availability Manager: optional, everything degrades to waitpid()/ping supervision.
    option(OTA_USE_HAM "Use the QNX High Availability Manager if libham is available" ON)
    if(OTA_USE_HAM)
        find_library(HAM_LIB ham PATHS ${QNX_LIB_DIRS} NO_DEFAULT_PATH)
    endif()
    if(HAM_LIB)
        message(STATUS "HAM supervision enabled (${HAM_LIB})")
    else()
        message(STATUS "HAM supervision disabled (libham not found or OTA_USE_HAM=OFF)")
    endif()

    # Security policies: ota-core spawns workers with a policy type (no-op if no policy is pushed).
    option(OTA_USE_SECPOL "Spawn workers with secpol types if libsecpol is available" ON)
    if(OTA_USE_SECPOL)
        find_library(SECPOL_LIB secpol PATHS ${QNX_LIB_DIRS} NO_DEFAULT_PATH)
    endif()
    if(SECPOL_LIB)
        message(STATUS "secpol spawn types enabled (${SECPOL_LIB})")
    else()
        message(STATUS "secpol spawn types disabled (libsecpol not found or OTA_USE_SECPOL=OFF)")
    endif()

    # libslog2 for logging; libc already provides message passing, resmgr and shm.
    function(add_worker name version inject)
        add_executable(${name} ${TARGET_DIR}/ecu-worker/main.c)
        target_compile_definitions(${name} PRIVATE
            ECU_VERSION="${version}" ECU_INJECT=${inject})
        target_link_libraries(${name} PRIVATE ecu_common slog2)
        if(HAM_LIB)
            target_compile_definitions(${name} PRIVATE ECU_WITH_HAM)
            target_link_libraries(${name} PRIVATE ${HAM_LIB})
        endif()
        install(TARGETS ${name} RUNTIME DESTINATION bin)
    endfunction()

    add_worker(ecu-worker         ${ECU_VERSION}       ECU_INJECT_NONE)
    add_worker(ecu-worker-v2      ${ECU_UPDATE_VERSION} ECU_INJECT_NONE)
    add_worker(ecu-worker-segv    ${ECU_FAULT_VERSION} ECU_INJECT_SEGV)
    add_worker(ecu-worker-hang    ${ECU_FAULT_VERSION} ECU_INJECT_HANG)
    add_worker(ecu-worker-latency ${ECU_FAULT_VERSION} ECU_INJECT_LATENCY)
    add_worker(ecu-worker-leak    ${ECU_FAULT_VERSION} ECU_INJECT_LEAK)
    add_worker(ecu-worker-malicious ${ECU_FAULT_VERSION} ECU_INJECT_MALICIOUS)

    add_executable(service-proxy ${TARGET_DIR}/service-proxy/main.c ${TARGET_DIR}/common/ecu_peer.c)
    target_link_libraries(service-proxy PRIVATE ecu_common slog2)

    add_executable(ecuctl ${TARGET_DIR}/tools/ecuctl.c)
    target_link_libraries(ecuctl PRIVATE ecu_common)

    add_executable(sovd-gateway ${GW_DIR}/main.c ${GW_DIR}/backend_qnx.c)
    target_compile_definitions(sovd-gateway PRIVATE SOVD_GATEWAY_VERSION="${SOVD_GATEWAY_VERSION}")
    target_link_libraries(sovd-gateway PRIVATE sovd_core slog2parse slog2)

    add_executable(ota-core ${OTA_DIR}/main.c ${OTA_DIR}/platform_qnx.c ${TARGET_DIR}/common/ecu_peer.c)
    target_link_libraries(ota-core PRIVATE ota_lib slog2parse slog2)
    if(HAM_LIB)
        target_compile_definitions(ota-core PRIVATE OTA_WITH_HAM)
        target_link_libraries(ota-core PRIVATE ${HAM_LIB})
    endif()
    if(SECPOL_LIB)
        target_compile_definitions(ota-core PRIVATE OTA_WITH_SECPOL)
        target_link_libraries(ota-core PRIVATE ${SECPOL_LIB})
    endif()

    install(TARGETS service-proxy ecuctl sovd-gateway ota-core RUNTIME DESTINATION bin)
    install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/host/dashboard/ DESTINATION share/dashboard)
    install(PROGRAMS ${TARGET_DIR}/image/start-ecus.sh ${TARGET_DIR}/image/smoke-test.sh
                     ${TARGET_DIR}/image/return_to_factory_state.sh DESTINATION bin)

    install(DIRECTORY ${TARGET_DIR}/config/ DESTINATION etc/ecu FILES_MATCHING PATTERN "*.conf")
    install(FILES ${TARGET_DIR}/security/sovd.policy DESTINATION etc/security)
else()
    # Simulated workers/proxies for host development and tests.
    add_library(fleet_sim STATIC ${CMAKE_CURRENT_SOURCE_DIR}/host/sim/fleet_sim.c)
    target_include_directories(fleet_sim PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/host/sim)
    target_link_libraries(fleet_sim PUBLIC sovd_core ota_lib)

    # Host build of the gateway: simulated fleet + real ota-core engine in-process.
    add_executable(sovd-gateway-sim ${GW_DIR}/main.c ${GW_DIR}/backend_sim.c)
    target_compile_definitions(sovd-gateway-sim PRIVATE
        SOVD_GATEWAY_VERSION="${SOVD_GATEWAY_VERSION}"
        SOVD_SIM_CONFIG_DIR="${TARGET_DIR}/config")
    target_link_libraries(sovd-gateway-sim PRIVATE sovd_core ota_lib fleet_sim)

    # Package signing tool.
    add_executable(ota-pack ${CMAKE_CURRENT_SOURCE_DIR}/host/ota-pack/ota_pack.c)
    target_link_libraries(ota-pack PRIVATE ota_lib)

    include(CTest)
    if(BUILD_TESTING)
        add_subdirectory(tests/host)
    endif()
endif()
