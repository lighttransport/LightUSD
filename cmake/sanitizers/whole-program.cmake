# Compile and link every target below this directory with the selected
# sanitizers (see SANITIZE_WHOLE_PROGRAM in the top-level CMakeLists.txt).
set(_whole_flags "")
if(SANITIZE_ADDRESS)
  string(APPEND _whole_flags " -fsanitize=address")
endif()
if(SANITIZE_UNDEFINED)
  # The core library is built with -fno-rtti, which the vptr check needs.
  string(APPEND _whole_flags " -fsanitize=undefined -fno-sanitize=vptr")
endif()
if(SANITIZE_THREAD)
  string(APPEND _whole_flags " -fsanitize=thread")
endif()
if(_whole_flags)
  set(SANITIZE_WHOLE_PROGRAM_ACTIVE ON) # add_sanitizers() has nothing to add
  string(APPEND _whole_flags " -g -fno-omit-frame-pointer")
  string(APPEND CMAKE_C_FLAGS "${_whole_flags}")
  string(APPEND CMAKE_CXX_FLAGS "${_whole_flags}")
  string(APPEND CMAKE_EXE_LINKER_FLAGS "${_whole_flags}")
  string(APPEND CMAKE_SHARED_LINKER_FLAGS "${_whole_flags}")
endif()

# ThreadSanitizer does not intercept glibc's C11 thrd_create (LightRT uses it):
# threads it does not know crash its runtime. Link pthread-based versions into
# every program.
if(SANITIZE_THREAD AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(_shim ${CMAKE_BINARY_DIR}/libtsan_c11_threads.a)
  set(_saved_type ${CMAKE_TRY_COMPILE_TARGET_TYPE})
  set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
  try_compile(_shim_ok ${CMAKE_BINARY_DIR}/tsan_c11_threads
              ${CMAKE_CURRENT_LIST_DIR}/tsan-c11-threads.c
              OUTPUT_VARIABLE _shim_log COPY_FILE ${_shim})
  set(CMAKE_TRY_COMPILE_TARGET_TYPE ${_saved_type})
  if(NOT _shim_ok)
    message(FATAL_ERROR "Cannot build the C11 threads shim for ThreadSanitizer:\n${_shim_log}")
  endif()
  string(APPEND CMAKE_EXE_LINKER_FLAGS
         " -Wl,--whole-archive ${_shim} -Wl,--no-whole-archive")
endif()
