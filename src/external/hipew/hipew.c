/*
 * hipew.c — implementation of the minimal HIP / hiprtc runtime loader.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "hipew.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef HMODULE hipew_lib_t;
#else
#include <dlfcn.h>
#include <glob.h>
typedef void *hipew_lib_t;
#endif

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

/* --- entry-point definitions ---------------------------------------------- */
thipInit hipInit;
thipDriverGetVersion hipDriverGetVersion;
thipGetDeviceCount hipGetDeviceCount;
thipSetDevice hipSetDevice;
thipDeviceGet hipDeviceGet;
thipDeviceGetName hipDeviceGetName;
thipMalloc hipMalloc;
thipFree hipFree;
thipMemGetInfo hipMemGetInfo;
thipMemcpyHtoD hipMemcpyHtoD;
thipMemcpyDtoH hipMemcpyDtoH;
thipMemcpyDtoHAsync hipMemcpyDtoHAsync;
thipHostMalloc hipHostMalloc;
thipHostFree hipHostFree;
thipStreamCreate hipStreamCreate;
thipStreamDestroy hipStreamDestroy;
thipStreamSynchronize hipStreamSynchronize;
thipEventCreate hipEventCreate;
thipEventDestroy hipEventDestroy;
thipEventRecord hipEventRecord;
thipEventElapsedTime hipEventElapsedTime;
thipModuleLoadData hipModuleLoadData;
thipModuleUnload hipModuleUnload;
thipModuleGetFunction hipModuleGetFunction;
thipModuleGetGlobal hipModuleGetGlobal;
thipMemsetD32Async hipMemsetD32Async;
thipMemcpyHtoDAsync hipMemcpyHtoDAsync;
thipEventSynchronize hipEventSynchronize;
thipModuleOccupancyMaxActiveBlocksPerMultiprocessor hipModuleOccupancyMaxActiveBlocksPerMultiprocessor;
thipDeviceGetAttribute hipDeviceGetAttribute;
thipModuleLaunchKernel hipModuleLaunchKernel;
thipDeviceSynchronize hipDeviceSynchronize;
thipGetErrorString hipGetErrorString;

thiprtcCreateProgram hiprtcCreateProgram;
thiprtcCompileProgram hiprtcCompileProgram;
thiprtcGetCodeSize hiprtcGetCodeSize;
thiprtcGetCode hiprtcGetCode;
thiprtcGetProgramLogSize hiprtcGetProgramLogSize;
thiprtcGetProgramLog hiprtcGetProgramLog;
thiprtcDestroyProgram hiprtcDestroyProgram;
thiprtcGetErrorString hiprtcGetErrorString;

static hipew_lib_t g_hip_lib = NULL;
static hipew_lib_t g_hiprtc_lib = NULL;
static int g_inited_mask = 0;
static int g_result = HIPEW_ERROR_NOT_INITIALIZED;

#ifndef _WIN32
static hipew_lib_t hipew_try_root(const char *root,
                                  const char *const *names) {
  if (!root || !root[0]) return NULL;
  char path[1024];
  for (int i = 0; names[i]; ++i) {
    if (snprintf(path, sizeof(path), "%s/%s", root, names[i]) >=
        (int)sizeof(path))
      continue;
    hipew_lib_t h = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (h) return h;
  }
  /* HIP_PATH/ROCM_PATH conventionally points at the ROCm root. */
  for (int i = 0; names[i]; ++i) {
    if (snprintf(path, sizeof(path), "%s/lib/%s", root, names[i]) >=
        (int)sizeof(path))
      continue;
    hipew_lib_t h = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (h) return h;
  }
  return NULL;
}
#endif

static hipew_lib_t hipew_dlopen(const char *const *names) {
#ifndef _WIN32
  /* ROCm installations are frequently unpacked under /opt and are not
   * registered with ldconfig. Try the conventional environment roots and
   * the versioned layout used by current ROCm packages so dynamic clients do
   * not need to export LD_LIBRARY_PATH just to discover HIP. */
  const char *roots[] = {getenv("HIP_PATH"), getenv("ROCM_PATH"),
                         "/opt/rocm/lib", NULL};
  for (int r = 0; roots[r]; ++r) {
    hipew_lib_t h = hipew_try_root(roots[r], names);
    if (h) return h;
  }
  glob_t versioned_rocm;
  if (glob("/opt/rocm/core-*/lib", 0, NULL, &versioned_rocm) == 0) {
    for (size_t i = 0; i < versioned_rocm.gl_pathc; ++i) {
      hipew_lib_t h = hipew_try_root(versioned_rocm.gl_pathv[i], names);
      if (h) {
        globfree(&versioned_rocm);
        return h;
      }
    }
    globfree(&versioned_rocm);
  }
#endif
  for (int i = 0; names[i]; i++) {
#ifdef _WIN32
    hipew_lib_t h = LoadLibraryA(names[i]);
#else
    hipew_lib_t h = dlopen(names[i], RTLD_NOW | RTLD_GLOBAL);
#endif
    if (h) return h;
  }
  return NULL;
}

static void *hipew_dlsym(hipew_lib_t lib, const char *name) {
#ifdef _WIN32
  return (void *)GetProcAddress(lib, name);
#else
  return dlsym(lib, name);
#endif
}

/* Resolve `sym` from `lib` into `*dst`; set the local `ok` flag to 0 on miss. */
#define HIPEW_FIND(lib, dst, type, sym)            \
  do {                                             \
    *(void **)(&dst) = hipew_dlsym((lib), #sym);   \
    if (!dst) ok = 0;                              \
  } while (0)

int hipewInit(unsigned int mask) {
  /* Already attempted: return the cached outcome (only re-try parts not yet
   * satisfied is overkill — callers pass a fixed mask). */
  if (g_inited_mask == (int)mask && g_result != HIPEW_ERROR_NOT_INITIALIZED) {
    return g_result;
  }

  int ok = 1;

  if (mask & HIPEW_INIT_HIP) {
    if (!g_hip_lib) {
      static const char *const hip_names[] = {
#ifdef _WIN32
          "amdhip64.dll", "amdhip64_7.dll", "amdhip64_6.dll",
#else
          "libamdhip64.so", "libamdhip64.so.7", "libamdhip64.so.6",
          "libamdhip64.so.5",
#endif
          NULL};
      g_hip_lib = hipew_dlopen(hip_names);
    }
    if (!g_hip_lib) {
#ifndef _WIN32
      const char *detail = dlerror();
      if (detail) fprintf(stderr, "hipew: HIP dlopen failed: %s\n", detail);
#endif
      g_inited_mask = (int)mask;
      g_result = HIPEW_ERROR_OPEN_FAILED;
      return g_result;
    }
    HIPEW_FIND(g_hip_lib, hipInit, thipInit, hipInit);
    HIPEW_FIND(g_hip_lib, hipDriverGetVersion, thipDriverGetVersion,
               hipDriverGetVersion);
    HIPEW_FIND(g_hip_lib, hipGetDeviceCount, thipGetDeviceCount,
               hipGetDeviceCount);
    HIPEW_FIND(g_hip_lib, hipSetDevice, thipSetDevice, hipSetDevice);
    HIPEW_FIND(g_hip_lib, hipDeviceGet, thipDeviceGet, hipDeviceGet);
    HIPEW_FIND(g_hip_lib, hipDeviceGetName, thipDeviceGetName, hipDeviceGetName);
    HIPEW_FIND(g_hip_lib, hipMalloc, thipMalloc, hipMalloc);
    HIPEW_FIND(g_hip_lib, hipFree, thipFree, hipFree);
    HIPEW_FIND(g_hip_lib, hipMemGetInfo, thipMemGetInfo, hipMemGetInfo);
    HIPEW_FIND(g_hip_lib, hipMemcpyHtoD, thipMemcpyHtoD, hipMemcpyHtoD);
    HIPEW_FIND(g_hip_lib, hipMemcpyDtoH, thipMemcpyDtoH, hipMemcpyDtoH);
    HIPEW_FIND(g_hip_lib, hipMemcpyDtoHAsync, thipMemcpyDtoHAsync,
               hipMemcpyDtoHAsync);
    HIPEW_FIND(g_hip_lib, hipHostMalloc, thipHostMalloc, hipHostMalloc);
    HIPEW_FIND(g_hip_lib, hipHostFree, thipHostFree, hipHostFree);
    HIPEW_FIND(g_hip_lib, hipStreamCreate, thipStreamCreate, hipStreamCreate);
    HIPEW_FIND(g_hip_lib, hipStreamDestroy, thipStreamDestroy,
               hipStreamDestroy);
    HIPEW_FIND(g_hip_lib, hipStreamSynchronize, thipStreamSynchronize,
               hipStreamSynchronize);
    HIPEW_FIND(g_hip_lib, hipEventCreate, thipEventCreate, hipEventCreate);
    HIPEW_FIND(g_hip_lib, hipEventDestroy, thipEventDestroy, hipEventDestroy);
    HIPEW_FIND(g_hip_lib, hipEventRecord, thipEventRecord, hipEventRecord);
    HIPEW_FIND(g_hip_lib, hipEventElapsedTime, thipEventElapsedTime,
               hipEventElapsedTime);
    HIPEW_FIND(g_hip_lib, hipModuleLoadData, thipModuleLoadData,
               hipModuleLoadData);
    HIPEW_FIND(g_hip_lib, hipModuleUnload, thipModuleUnload, hipModuleUnload);
    HIPEW_FIND(g_hip_lib, hipModuleGetFunction, thipModuleGetFunction,
               hipModuleGetFunction);
    /* Optional (diagnostics only): absent symbols leave it null. */
    hipModuleGetGlobal = (thipModuleGetGlobal)hipew_dlsym(g_hip_lib, "hipModuleGetGlobal");
    /* Optional (the queue wavefront): absent symbols leave them null. */
    hipMemsetD32Async = (thipMemsetD32Async)hipew_dlsym(g_hip_lib, "hipMemsetD32Async");
    hipMemcpyHtoDAsync = (thipMemcpyHtoDAsync)hipew_dlsym(g_hip_lib, "hipMemcpyHtoDAsync");
    hipEventSynchronize = (thipEventSynchronize)hipew_dlsym(g_hip_lib, "hipEventSynchronize");
    hipModuleOccupancyMaxActiveBlocksPerMultiprocessor =
        (thipModuleOccupancyMaxActiveBlocksPerMultiprocessor)hipew_dlsym(
            g_hip_lib, "hipModuleOccupancyMaxActiveBlocksPerMultiprocessor");
    hipDeviceGetAttribute = (thipDeviceGetAttribute)hipew_dlsym(g_hip_lib, "hipDeviceGetAttribute");
    HIPEW_FIND(g_hip_lib, hipModuleLaunchKernel, thipModuleLaunchKernel,
               hipModuleLaunchKernel);
    HIPEW_FIND(g_hip_lib, hipDeviceSynchronize, thipDeviceSynchronize,
               hipDeviceSynchronize);
    HIPEW_FIND(g_hip_lib, hipGetErrorString, thipGetErrorString,
               hipGetErrorString);
  }

  if (mask & HIPEW_INIT_HIPRTC) {
    if (!g_hiprtc_lib) {
      static const char *const rtc_names[] = {
#ifdef _WIN32
          "hiprtc.dll", "hiprtc0507.dll", "hiprtc0506.dll",
#else
          "libhiprtc.so", "libhiprtc.so.7", "libhiprtc.so.6",
#endif
          NULL};
      g_hiprtc_lib = hipew_dlopen(rtc_names);
    }
    if (!g_hiprtc_lib) {
      g_inited_mask = (int)mask;
      g_result = HIPEW_ERROR_OPEN_FAILED;
      return g_result;
    }
    HIPEW_FIND(g_hiprtc_lib, hiprtcCreateProgram, thiprtcCreateProgram,
               hiprtcCreateProgram);
    HIPEW_FIND(g_hiprtc_lib, hiprtcCompileProgram, thiprtcCompileProgram,
               hiprtcCompileProgram);
    HIPEW_FIND(g_hiprtc_lib, hiprtcGetCodeSize, thiprtcGetCodeSize,
               hiprtcGetCodeSize);
    HIPEW_FIND(g_hiprtc_lib, hiprtcGetCode, thiprtcGetCode, hiprtcGetCode);
    HIPEW_FIND(g_hiprtc_lib, hiprtcGetProgramLogSize, thiprtcGetProgramLogSize,
               hiprtcGetProgramLogSize);
    HIPEW_FIND(g_hiprtc_lib, hiprtcGetProgramLog, thiprtcGetProgramLog,
               hiprtcGetProgramLog);
    HIPEW_FIND(g_hiprtc_lib, hiprtcDestroyProgram, thiprtcDestroyProgram,
               hiprtcDestroyProgram);
    HIPEW_FIND(g_hiprtc_lib, hiprtcGetErrorString, thiprtcGetErrorString,
               hiprtcGetErrorString);
  }

  g_inited_mask = (int)mask;
  g_result = ok ? HIPEW_SUCCESS : HIPEW_ERROR_OPEN_FAILED;
  return g_result;
}
