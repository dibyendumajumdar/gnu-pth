# Native x64 backend
if(NOT MSVC OR NOT CMAKE_C_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
    message(FATAL_ERROR "Native Windows builds require MSVC targeting x64")
endif()
foreach(opt BUILD_SHARED_LIBS PTH_BUILD_PTHREAD PTH_SYSCALL_SOFT PTH_SYSCALL_HARD
            PTH_SCHED_POLL PTH_SCHED_EPOLL PTH_SCHED_KQUEUE)
    if(${opt})
        message(FATAL_ERROR "${opt} is unsupported on native Windows")
    endif()
endforeach()
if(PTH_MCTX_MTH AND NOT PTH_MCTX_MTH STREQUAL "fiber")
    message(FATAL_ERROR "Windows requires PTH_MCTX_MTH=fiber")
endif()

include(CheckCSourceCompiles)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
check_c_source_compiles([=[
    #include <windows.h>
    static VOID WINAPI entry(void *arg) { SwitchToFiber(arg); }
    int main(void) {
        void *host = ConvertThreadToFiberEx(NULL, 0);
        void *fiber = CreateFiberEx(0, 0, 0, entry, host);
        DeleteFiber(fiber);
        return !ConvertFiberToThread();
    }
]=] PTH_HAVE_FIBERS)
if(NOT PTH_HAVE_FIBERS)
    message(FATAL_ERROR "Win32 fiber APIs required")
endif()
set(CMAKE_REQUIRED_LIBRARIES synchronization)
check_c_source_compiles([=[
    #include <windows.h>
    int main(void) {
        volatile LONG word = 0;
        LONG held = 1;
        WakeByAddressSingle((void *)&word);
        return !WaitOnAddress(&word, &held, sizeof(held), 0);
    }
]=] PTH_HAVE_WAIT_ON_ADDRESS)
unset(CMAKE_REQUIRED_LIBRARIES)
if(NOT PTH_HAVE_WAIT_ON_ADDRESS)
    message(FATAL_ERROR "WaitOnAddress required: use a Windows 8 or newer SDK")
endif()
if(PTH_MP)
    check_c_source_compiles([=[
        #include <threads.h>
        static int worker(void *arg) { return 0; }
        int main(void) {
            thrd_t t;
            int result;
            return thrd_create(&t, worker, 0) != thrd_success ||
                   thrd_join(t, &result) != thrd_success;
        }
    ]=] PTH_HAVE_C11_THREADS)
    if(NOT PTH_HAVE_C11_THREADS)
        message(FATAL_ERROR "PTH_MP requires C11 <threads.h>: use Visual Studio 2022 17.8 or newer, or configure with -DPTH_MP=OFF")
    endif()
    check_c_source_compiles([=[
        #include <windows.h>
        int main(void) {
            volatile LONG count = 0;
            void *volatile inbox = NULL;
            InterlockedExchangePointer(&inbox, &count);
            return InterlockedCompareExchange(&count, 1, 0) ||
                   !InterlockedCompareExchangePointer(&inbox, NULL, NULL);
        }
    ]=] PTH_HAVE_INTERLOCKED)
    if(NOT PTH_HAVE_INTERLOCKED)
        message(FATAL_ERROR "PTH_MP requires Windows Interlocked operations")
    endif()
endif()

set(HAVE_STRUCT_TIMESPEC 1)
set(PTH_MCTX_MTH fiber)
set(PTH_MCTX_DSP fiber)
set(PTH_MCTX_STK fiber)
set(PTH_STACKGROWTH -1)
set(PTH_NSIG 0)
set(PTH_FDSETSIZE 0)
set(PTH_SYSCALL_SOFT 0)
set(PTH_SYSCALL_HARD 0)
set(PTH_EXT_SFIO 0)
configure_file(cmake/pth_acdef.h.cmake.in "${GEN}/pth_acdef.h" @ONLY)
configure_file(pth_acmac.h.in "${GEN}/pth_acmac.h" @ONLY)
configure_file(pth.h.in "${GEN}/pth.h" @ONLY)

set(win_sources
    pth_debug.c pth_errno.c pth_ring.c pth_win32.c pth_wepoll.c
    pth_winsock.c pth_clean.c pth_time.c
    pth_tcb.c pth_util.c pth_pqueue.c pth_event.c pth_sched.c pth_data.c
    pth_msg.c pth_cancel.c pth_sync.c pth_attr.c pth_lib.c)
set(_hsrc_paths ${win_sources})
list(TRANSFORM _hsrc_paths PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
set(generator "${CMAKE_CURRENT_SOURCE_DIR}/cmake/scpp.py")
add_custom_command(OUTPUT "${GEN}/pth_p.h"
    COMMAND Python3::Interpreter "${generator}" "${GEN}/pth_p.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/pth_p.h.in" ${_hsrc_paths}
    DEPENDS "${generator}" pth_p.h.in pth_atomic.h ${_hsrc_paths}
    VERBATIM)
add_custom_target(pth_p_h ALL DEPENDS "${GEN}/pth_p.h")
include(GNUInstallDirs)
function(pth_windows_library target)
    add_library(${target} STATIC ${win_sources} pth_vers.c wepoll/wepoll.c)
    add_dependencies(${target} pth_p_h)
    target_link_libraries(${target} PUBLIC ws2_32 synchronization)
    target_include_directories(${target}
        PUBLIC "$<BUILD_INTERFACE:${GEN}>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    if(PTH_MP)
        target_compile_definitions(${target} PUBLIC PTH_MP)
    endif()
    if(PTH_COND_LEGACY_YIELD)
        target_compile_definitions(${target} PRIVATE PTH_COND_LEGACY_YIELD)
    endif()
endfunction()

pth_windows_library(pth)
set_target_properties(pth PROPERTIES DEBUG_POSTFIX d)

option(PTH_BUILD_BENCHMARKS "Build native Windows measurements" OFF)
if(PTH_BUILD_BENCHMARKS)
    add_executable(bench_windows bench_windows.c)
    target_link_libraries(bench_windows PRIVATE pth psapi ntdll)
    target_include_directories(bench_windows PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    if(PTH_MP)
        foreach(bench test_mutexcontend test_syncbench)
            add_executable(${bench} ${bench}.c)
            target_link_libraries(${bench} PRIVATE pth)
        endforeach()
    endif()
endif()

if(PTH_BUILD_TESTS)
    enable_testing()
    # Keep injection points and test helpers out of the installed library.
    pth_windows_library(pth_instrumented)
    target_compile_definitions(pth_instrumented PRIVATE PTH_WIN_TEST)
    foreach(test test_windows_wepoll test_windows_lifecycle)
        add_executable(${test} ${test}.c)
        target_link_libraries(${test} PRIVATE pth_instrumented)
        add_test(NAME ${test} COMMAND ${test})
        set_tests_properties(${test} PROPERTIES TIMEOUT 60)
    endforeach()
    target_link_libraries(test_windows_lifecycle PRIVATE psapi)
    add_executable(test_windows_header test_windows_header.c)
    target_include_directories(test_windows_header PRIVATE "${GEN}")
    add_dependencies(test_windows_header pth_p_h)
    add_test(NAME test_windows_header COMMAND test_windows_header)
    set(win_tests test_windows_netio test_windows_fiber test_std test_sync test_mutexfair)
    if(PTH_MP)
        add_executable(test_cancel_mp test_cancelraise_mp.c)
        target_link_libraries(test_cancel_mp PRIVATE pth)
        add_test(NAME test_cancel_mp COMMAND test_cancel_mp)
        set_tests_properties(test_cancel_mp PROPERTIES TIMEOUT 30)
        list(APPEND win_tests test_mpsched test_join_mp test_mutexfair_mp
             test_msgport_mp test_syncstress test_windows_mp test_windows_wakerace
             test_suspend_mp test_cancelblock_mp test_once_mp test_oncecancel_mp)
    endif()
    foreach(test IN LISTS win_tests)
        add_executable(${test} ${test}.c)
        target_link_libraries(${test} PRIVATE pth)
        add_test(NAME ${test} COMMAND ${test})
        set_tests_properties(${test} PROPERTIES TIMEOUT 30)
    endforeach()
    target_link_libraries(test_windows_fiber PRIVATE psapi)
    # Built with the tests but run only on request, for example
    # -DPTH_ENDURANCE_SECONDS=300.
    set(PTH_ENDURANCE_SECONDS 0 CACHE STRING "Run the endurance test for this long (0 = skip)")
    add_executable(test_windows_endurance test_windows_endurance.c)
    target_link_libraries(test_windows_endurance PRIVATE pth psapi)
    if(PTH_ENDURANCE_SECONDS GREATER 0)
        add_test(NAME test_windows_endurance
                 COMMAND test_windows_endurance ${PTH_ENDURANCE_SECONDS})
        math(EXPR endurance_timeout "${PTH_ENDURANCE_SECONDS} + 120")
        set_tests_properties(test_windows_endurance PROPERTIES TIMEOUT ${endurance_timeout})
    endif()
endif()

include(CMakePackageConfigHelpers)
set(pth_config_dir "${CMAKE_INSTALL_LIBDIR}/cmake/pth")
write_basic_package_version_file("${GEN}/pthConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}" COMPATIBILITY SameMajorVersion)
install(TARGETS pth EXPORT pthTargets ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(EXPORT pthTargets FILE pthConfig.cmake NAMESPACE pth:: DESTINATION "${pth_config_dir}")
install(FILES "${GEN}/pthConfigVersion.cmake" DESTINATION "${pth_config_dir}")
install(FILES "${GEN}/pth.h" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(FILES COPYING pth.pod WINDOWS-DESIGN.md DESTINATION "${CMAKE_INSTALL_DOCDIR}")
install(FILES wepoll/LICENSE wepoll/UPSTREAM.md DESTINATION "${CMAKE_INSTALL_DOCDIR}/wepoll")

if(PROJECT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(CPACK_GENERATOR ZIP)
    set(CPACK_PACKAGE_NAME "gnu-pth")
    set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
    set(CPACK_PACKAGE_FILE_NAME "gnu-pth-${PROJECT_VERSION}-win64-mp-${PTH_MP}")
    include(CPack)
endif()
