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
        message(FATAL_ERROR "PTH_MP requires C11 threads on Windows")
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
add_library(pth STATIC ${win_sources} pth_vers.c wepoll/wepoll.c)
target_link_libraries(pth PUBLIC ws2_32)
add_dependencies(pth pth_p_h)
target_include_directories(pth PUBLIC "${GEN}" PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(pth PRIVATE _CRT_SECURE_NO_WARNINGS)
if(PTH_MP)
    target_compile_definitions(pth PUBLIC PTH_MP)
endif()
if(PTH_COND_LEGACY_YIELD)
    target_compile_definitions(pth PRIVATE PTH_COND_LEGACY_YIELD)
endif()

if(PTH_BUILD_TESTS)
    enable_testing()
    target_compile_definitions(pth PRIVATE PTH_WEPOLL_TEST)
    add_executable(test_windows_header test_windows_header.c)
    target_include_directories(test_windows_header PRIVATE "${GEN}")
    add_dependencies(test_windows_header pth_p_h)
    add_test(NAME test_windows_header COMMAND test_windows_header)
    set(win_tests test_windows_netio test_windows_wepoll test_windows_fiber test_std test_sync test_mutexfair)
    if(PTH_MP)
        list(APPEND win_tests test_mpsched test_join_mp test_mutexfair_mp
             test_msgport_mp test_syncstress test_windows_mp
             test_suspend_mp test_cancelblock_mp test_once_mp test_oncecancel_mp)
    endif()
    foreach(test IN LISTS win_tests)
        add_executable(${test} ${test}.c)
        target_link_libraries(${test} PRIVATE pth)
        add_test(NAME ${test} COMMAND ${test})
        set_tests_properties(${test} PROPERTIES TIMEOUT 30)
    endforeach()
    target_link_libraries(test_windows_fiber PRIVATE psapi)
endif()
