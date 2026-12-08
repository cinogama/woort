#pragma once

/*
woort_mem_os.h
OS-level virtual memory primitives.
*/

#include "woort.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

WOORT_NODISCARD size_t _woort_mem_os_page_size(void);
WOORT_NODISCARD /* OPTIONAL */ void* _woort_mem_os_reserve_memory(size_t size);
WOORT_NODISCARD int /* 0 means OK */ _woort_mem_os_commit_memory(void* addr, size_t size);
WOORT_NODISCARD int /* 0 means OK */ _woort_mem_os_decommit_memory(void* addr, size_t size);
WOORT_NODISCARD int /* 0 means OK */ _woort_mem_os_release_memory(void* addr, size_t size);

#ifdef __cplusplus
}
#endif
