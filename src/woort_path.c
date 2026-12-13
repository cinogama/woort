#include "woort_path.h"

#include "woort_diagnosis.h"
#include "woort_platform.h"
#include "woort_spin.h"

#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <assert.h>
#include <stdbool.h>

#if defined(WOORT_PLATFORM_OS_WINDOWS)
#   include <windows.h>
#elif defined(WOORT_PLATFORM_OS_APPLE)
#   include <mach-o/dyld.h>
#   include <sys/param.h>
#   include <unistd.h>
#elif defined(WOORT_PLATFORM_OS_POSIX)
#   include <unistd.h>
#endif

#define WOORT_MAX_EXE_PATH_LEN 16384

static char* s_exe_path_cache = NULL;
static woort_RWSpinlock_t s_exe_path_lock;

void _woort_path_bootup(void)
{
    s_exe_path_cache = NULL;
    _woort_rwspinlock_init(&s_exe_path_lock);
}

void _woort_path_shutdown(void)
{
    _woort_rwspinlock_deinit(&s_exe_path_lock);

    free(s_exe_path_cache);
    s_exe_path_cache = NULL;
}

/* Copy a result string into the caller's buffer following the shared
   bounded-fill contract: when buf is NULL nothing is written (length query);
   otherwise at most bufsz content bytes are written and the NUL terminator
   is appended only if the result fits with room to spare. */
static void _path_fill_result(char* buf, size_t bufsz, const char* src, size_t len)
{
    assert(buf != NULL || bufsz == 0);

    if (buf == NULL)
        return;

    const size_t copy = (len < bufsz) ? len : bufsz;
    memcpy(buf, src, copy);
    if (len < bufsz)
        buf[len] = '\0';
}

WOORT_NODISCARD static bool _path_build_exe_cache(void)
{
    char* full_path = NULL;
    bool perm_fail = false;

#if defined(WOORT_PLATFORM_OS_WINDOWS)
    {
        wchar_t wbuf[WOORT_MAX_EXE_PATH_LEN];
        DWORD len = GetModuleFileNameW(NULL, wbuf, WOORT_MAX_EXE_PATH_LEN);
        if (len == 0 || len >= WOORT_MAX_EXE_PATH_LEN)
            perm_fail = true;
        else
        {
            size_t u8len;
            char* u8path = woort_u16strtou8(
                (const char16_t*)wbuf, (size_t)len, &u8len);
            if (u8path == NULL)
                return false;   /* OOM: retryable */
            full_path = u8path;
        }
    }
#elif defined(WOORT_PLATFORM_OS_APPLE)
    {
        char buf[WOORT_MAX_EXE_PATH_LEN];
        uint32_t size = WOORT_MAX_EXE_PATH_LEN;
        if (_NSGetExecutablePath(buf, &size) != 0)
            perm_fail = true;
        else
        {
            char resolved[WOORT_MAX_EXE_PATH_LEN];
            const char* src = buf;
            if (realpath(buf, resolved) != NULL)
                src = resolved;
            full_path = (char*)malloc(strlen(src) + 1);
            if (full_path != NULL)
                strcpy(full_path, src);
            /* else: OOM, falls through */
        }
    }
#elif defined(WOORT_PLATFORM_OS_POSIX)
    {
        char buf[WOORT_MAX_EXE_PATH_LEN];
        ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (len < 0 || (size_t)len >= sizeof(buf) - 1)
            perm_fail = true;
        else
        {
            buf[len] = '\0';
            full_path = (char*)malloc((size_t)len + 1);
            if (full_path != NULL)
                strcpy(full_path, buf);
            /* else: OOM, falls through */
        }
    }
#else
    perm_fail = true;
#endif

    if (perm_fail)
    {
        /* Cache an empty string so we don't retry the OS on every call. */
        (void)woort_set_exe_path("");
        return false;
    }

    if (full_path == NULL)
        return false;   /* OOM: retryable */

    /* Extract the directory part in-place: it is always shorter than
       full_path, so it fits within full_path's own buffer. woort_set_exe_path
       then copies just the directory into a tightly-sized cache entry. */
    (void)woort_get_file_loc(full_path, full_path, strlen(full_path) + 1);
    const bool result = woort_set_exe_path(full_path);
    free(full_path);

    return result;
}

WOORT_NODISCARD bool woort_set_exe_path(const char* path)
{
    const size_t len = strlen(path);
    char* const new_exe_path = (char*)malloc(len + 1);

    if (new_exe_path == NULL)
        return false;

    strcpy(new_exe_path, path);

    _woort_rwspinlock_write_lock(&s_exe_path_lock);

    char* const old_exe_path = s_exe_path_cache;
    s_exe_path_cache = new_exe_path;

    _woort_rwspinlock_write_unlock(&s_exe_path_lock);

    free(old_exe_path);

    return true;
}

WOORT_NODISCARD size_t woort_exe_path(/* OPTIONAL */ char* buf, size_t bufsz)
{
    /* Fast path: cache already built, read under read-lock. */
    _woort_rwspinlock_read_lock(&s_exe_path_lock);
    if (s_exe_path_cache != NULL)
    {
        const size_t len = strlen(s_exe_path_cache);
        _path_fill_result(buf, bufsz, s_exe_path_cache, len);
        _woort_rwspinlock_read_unlock(&s_exe_path_lock);
        return len;
    }
    _woort_rwspinlock_read_unlock(&s_exe_path_lock);

    /* Slow path: build cache. _path_build_exe_cache delegates to
       woort_set_exe_path which acquires the write-lock internally, so we
       must not hold it here. */
    (void)_path_build_exe_cache();

    /* Re-read under read-lock; OOM may have left the cache empty. */
    _woort_rwspinlock_read_lock(&s_exe_path_lock);
    if (s_exe_path_cache == NULL)
    {
        _woort_rwspinlock_read_unlock(&s_exe_path_lock);
        return 0;
    }

    {
        const size_t len = strlen(s_exe_path_cache);
        _path_fill_result(buf, bufsz, s_exe_path_cache, len);
        _woort_rwspinlock_read_unlock(&s_exe_path_lock);
        return len;
    }
}

WOORT_NODISCARD size_t woort_work_path(/* OPTIONAL */ char* buf, size_t bufsz)
{
#if defined(WOORT_PLATFORM_OS_WINDOWS)
    {
        wchar_t wbuf[WOORT_MAX_EXE_PATH_LEN];
        DWORD wlen = GetCurrentDirectoryW(WOORT_MAX_EXE_PATH_LEN, wbuf);
        if (wlen == 0 || wlen >= WOORT_MAX_EXE_PATH_LEN)
            return 0;

        size_t u8len;
        char* u8 = woort_u16strtou8(
            (const char16_t*)wbuf, (size_t)wlen, &u8len);
        if (u8 == NULL)
            return 0;

        woort_normalize_path(u8);

        _path_fill_result(buf, bufsz, u8, u8len);
        free(u8);
        return u8len;
    }
#elif defined(WOORT_PLATFORM_OS_POSIX)
    {
        char tmp[WOORT_MAX_EXE_PATH_LEN];
        if (getcwd(tmp, sizeof(tmp)) == NULL)
            return 0;

        woort_normalize_path(tmp);
        const size_t len = strlen(tmp);

        _path_fill_result(buf, bufsz, tmp, len);
        return len;
    }
#else
    (void)buf;
    (void)bufsz;
    return 0;
#endif
}

WOORT_NODISCARD bool woort_set_work_path(const char* path)
{
#if defined(WOORT_PLATFORM_OS_WINDOWS)
    {
        size_t wlen;
        char16_t* wpath = woort_u8strtou16(path, strlen(path), &wlen);
        if (wpath == NULL)
            return false;

        BOOL ok = SetCurrentDirectoryW((const wchar_t*)wpath);
        free(wpath);
        return ok != 0;
    }
#elif defined(WOORT_PLATFORM_OS_POSIX)
    {
        return chdir(path) == 0;
    }
#else
    (void)path;
    return false;
#endif
}

WOORT_NODISCARD size_t woort_get_file_loc(
    /* OPTIONAL */ const char* path,
    /* OPTIONAL */ char* buf,
    size_t bufsz)
{
    assert(buf != NULL || bufsz == 0);

    if (path == NULL)
    {
        if (buf != NULL && bufsz != 0)
            buf[0] = '\0';
        return 0;
    }

    /* Locate the last directory separator (after normalization). Normalization
       only turns '\\' into '/' on Windows, so the separator position in the raw
       path is the same as in the normalized result. */
    const char* last = strrchr(path, '/');
#if defined(WOORT_PLATFORM_OS_WINDOWS)
    const char* lastbs = strrchr(path, '\\');
    if (lastbs > last)
        last = lastbs;
#endif
    const size_t result_len = (last != NULL) ? (size_t)(last - path) : 0;

    if (buf != NULL)
    {
        const size_t copy = (result_len < bufsz) ? result_len : bufsz;
        if (buf != path)
            memcpy(buf, path, copy);

        /* Normalize only the written prefix: a truncated result is not
           NUL-terminated, so woort_normalize_path() cannot scan it safely. */
#if defined(WOORT_PLATFORM_OS_WINDOWS)
        for (size_t i = 0; i < copy; ++i)
        {
            if (buf[i] == '\\')
                buf[i] = '/';
        }
        if (copy >= 2 && buf[1] == ':' && buf[0] >= 'a' && buf[0] <= 'z')
            buf[0] = (char)(buf[0] - 'a' + 'A');
#endif

        if (result_len < bufsz)
            buf[result_len] = '\0';
    }

    return result_len;
}

void woort_normalize_path(/* OPTIONAL */ char* path)
{
    if (path == NULL)
        return;

#if defined(WOORT_PLATFORM_OS_WINDOWS)
    for (char* p = path; *p != '\0'; p++)
    {
        if (*p == '\\')
            *p = '/';
    }

    if (path[0] != '\0' && path[1] == ':')
    {
        if (path[0] >= 'a' && path[0] <= 'z')
            path[0] = (char)(path[0] - 'a' + 'A');
    }
#else
    (void)path;
#endif
}
