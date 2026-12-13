#include "woort_vfs.h"

#include "woort_diagnosis.h"
#include "woort_hashmap.h"
#include "woort_util.h"
#include "woort_platform.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>

/* ================================================================
 *  Global VFS State
 * ================================================================ */

static woort_HashMap_t    s_vfs_entries;   /* hashmap of filepath -> woort_VFSEntry_t* */
static woort_RWSpinlock_t s_vfs_lock;      /* read-write spinlock        */

/* ================================================================
 *  Lifecycle
 * ================================================================ */

void _woort_vfs_bootup(void)
{
    _woort_hashmap_init(
        &s_vfs_entries,
        sizeof(const char*),
        sizeof(woort_VFSEntry_t*),
        _woort_util_cstr_hash,
        _woort_util_cstr_equal);
    _woort_rwspinlock_init(&s_vfs_lock);
}

WOORT_NODISCARD static bool _vfs_shutdown_foreach_callback(
    const void* key,
    void* value,
    /* OPTIONAL */ void* user_data)
{
    (void)key;
    (void)user_data;
    woort_VFSEntry_t* entry = *(woort_VFSEntry_t**)value;
    free(entry->m_filepath);
    free(entry->m_data);
    free(entry);
    return true;
}

void _woort_vfs_shutdown(void)
{
    _woort_rwspinlock_write_lock(&s_vfs_lock);
    (void)_woort_hashmap_foreach(&s_vfs_entries, _vfs_shutdown_foreach_callback, NULL);
    _woort_rwspinlock_write_unlock(&s_vfs_lock);

    _woort_hashmap_deinit(&s_vfs_entries);
    _woort_rwspinlock_deinit(&s_vfs_lock);
}

/* ================================================================
 *  Internal helpers
 * ================================================================ */

 /*
 Find a VFS entry by filepath.
 Must be called with at least a read lock held.
 Returns the entry pointer, or NULL if not found.
 */
WOORT_NODISCARD static /* OPTIONAL */ woort_VFSEntry_t* _vfs_find_entry(
    const char* filepath)
{
    void* value_addr;
    if (_woort_hashmap_find(&s_vfs_entries, &filepath, &value_addr))
        return *(woort_VFSEntry_t**)value_addr;
    return NULL;
}

/*
Free the storage owned by an entry (filepath, data, and the entry itself).
The entry must already have been removed from the registry and have a
reference count of zero.
*/
static void _vfs_entry_free(woort_VFSEntry_t* entry)
{
    assert(entry != NULL);
    free(entry->m_filepath);
    free(entry->m_data);
    free(entry);
}

/*
Drop one reference to an entry.  If the reference count falls to zero the
entry is freed immediately.  Safe to call with or without @p s_vfs_lock held:
when the count reaches zero no other thread can hold a reference, so the
entry is unreachable and freeing without the lock is safe.
*/
static void _vfs_entry_unref(woort_VFSEntry_t* entry)
{
    assert(entry != NULL);
    uint64_t old = _woort_atomic_fetch_sub(&entry->m_refcount, 1);
    if (old == 1)
        _vfs_entry_free(entry);
}

/* ================================================================
 *  Public API
 * ================================================================ */

WOORT_NODISCARD bool woort_vfs_create(
    const char* filepath,
    /* OPTIONAL */ const void* data,
    size_t length,
    bool enable_modify)
{
    assert(filepath != NULL);

    _woort_rwspinlock_write_lock(&s_vfs_lock);

    woort_VFSEntry_t* existing = _vfs_find_entry(filepath);
    if (existing != NULL)
    {
        if (!existing->m_enable_modify)
        {
            _woort_rwspinlock_write_unlock(&s_vfs_lock);
            return false;
        }

        /*
        Remove the old entry from the registry and drop the registry
        reference.  The entry survives if open handles still hold refs,
        so existing readers keep their data snapshot.
        */
        (void)_woort_hashmap_remove(&s_vfs_entries, &filepath);
        _vfs_entry_unref(existing);
    }

    /* Create new entry */
    woort_VFSEntry_t* entry = (woort_VFSEntry_t*)calloc(1, sizeof(woort_VFSEntry_t));
    if (entry == NULL)
    {
        _woort_rwspinlock_write_unlock(&s_vfs_lock);
        return false;
    }

    entry->m_filepath = (char*)malloc(strlen(filepath) + 1);
    if (entry->m_filepath == NULL)
    {
        free(entry);
        _woort_rwspinlock_write_unlock(&s_vfs_lock);
        return false;
    }
    strcpy(entry->m_filepath, filepath);

    if (length > 0)
    {
        entry->m_data = (char*)malloc(length);
        if (entry->m_data == NULL)
        {
            free(entry->m_filepath);
            free(entry);
            _woort_rwspinlock_write_unlock(&s_vfs_lock);
            return false;
        }
        if (data != NULL)
            memcpy(entry->m_data, data, length);
    }

    entry->m_data_length = length;
    entry->m_enable_modify = enable_modify;
    _woort_atomic_init(&entry->m_refcount, 1);   /* registry reference */

    woort_HashmapResult_t result = _woort_hashmap_insert(
        &s_vfs_entries, &entry->m_filepath, &entry);
    if (result != WOORT_HASHMAP_RESULT_OK)
    {
        _vfs_entry_free(entry);
        _woort_rwspinlock_write_unlock(&s_vfs_lock);
        return false;
    }

    _woort_rwspinlock_write_unlock(&s_vfs_lock);
    return true;
}

WOORT_NODISCARD bool woort_vfs_remove(const char* filepath)
{
    assert(filepath != NULL);

    _woort_rwspinlock_write_lock(&s_vfs_lock);

    woort_VFSEntry_t* entry = _vfs_find_entry(filepath);
    if (entry == NULL)
    {
        _woort_rwspinlock_write_unlock(&s_vfs_lock);
        return false;
    }

    if (!entry->m_enable_modify)
    {
        _woort_rwspinlock_write_unlock(&s_vfs_lock);
        return false;
    }

    if (!_woort_hashmap_remove(&s_vfs_entries, &filepath))
    {
        _woort_rwspinlock_write_unlock(&s_vfs_lock);
        return false;
    }

    _vfs_entry_unref(entry);   /* drop registry reference */

    _woort_rwspinlock_write_unlock(&s_vfs_lock);
    return true;
}

WOORT_NODISCARD bool woort_vfs_is_virtual_uri(/* OPTIONAL */ const char* uri)
{
    if (uri == NULL)
        return false;

    return strncmp(uri, WOORT_VFS_SCHEME, WOORT_VFS_SCHEME_LEN) == 0;
}

/**
 * @brief Look up a virtual file entry by path and acquire a reference.
 *
 * The path may be supplied with or without the "woovf://" prefix.
 * On success @p out_vfsentry receives a pointer to the entry whose lifetime
 * is extended until _vfs_close() is called.  The caller must not free
 * the entry directly.
 *
 * @param filepath     The virtual file path.
 * @param out_vfsentry Receives the entry pointer.
 * @return true if the file was found.
 */
WOORT_NODISCARD static bool _vfs_open(
    const char* filepath,
    woort_VFSEntry_t** out_vfsentry)
{
    assert(filepath != NULL);
    assert(out_vfsentry != NULL);

    const char* lookup_path = filepath;
    if (woort_vfs_is_virtual_uri(filepath))
        lookup_path = filepath + WOORT_VFS_SCHEME_LEN;

    _woort_rwspinlock_read_lock(&s_vfs_lock);

    woort_VFSEntry_t* const entry = _vfs_find_entry(lookup_path);
    if (entry == NULL)
    {
        _woort_rwspinlock_read_unlock(&s_vfs_lock);
        return false;
    }

    /*
    Increment the reference count while holding the read lock so that
    a concurrent woort_vfs_remove / woort_vfs_create cannot free the
    entry between the lookup and the increment.
    */
    (void)_woort_atomic_fetch_add(&entry->m_refcount, 1);
    *out_vfsentry = entry;

    _woort_rwspinlock_read_unlock(&s_vfs_lock);
    return true;
}

/**
 * @brief Release a reference acquired with _vfs_open().
 *
 * When the last reference is released (and the entry has been removed from
 * the registry), the entry is freed.
 *
 * @param entry  The entry pointer returned by _vfs_open().
 */
static void _vfs_close(woort_VFSEntry_t* entry)
{
    assert(entry != NULL);
    _vfs_entry_unref(entry);
}

WOORT_NODISCARD bool woort_vfs_exists(const char* filepath)
{
    assert(filepath != NULL);

    const char* lookup_path = filepath;
    if (woort_vfs_is_virtual_uri(filepath))
        lookup_path = filepath + WOORT_VFS_SCHEME_LEN;

    _woort_rwspinlock_read_lock(&s_vfs_lock);

    woort_VFSEntry_t* entry = _vfs_find_entry(lookup_path);

    _woort_rwspinlock_read_unlock(&s_vfs_lock);

    return entry != NULL;
}

typedef struct _woort_VfsGetAllPathsContext_t
{
    char** m_paths;
    size_t m_count;
    bool m_ok;

} _woort_VfsGetAllPathsContext_t;

WOORT_NODISCARD static bool _vfs_get_all_paths_foreach(
    const void* key,
    void* value,
    /* OPTIONAL */ void* user_data)
{
    (void)value;
    _woort_VfsGetAllPathsContext_t* const ctx =
        (_woort_VfsGetAllPathsContext_t*)user_data;
    const char* filepath = *(const char**)key;

    char* const path = (char*)malloc(strlen(filepath) + 1);
    if (path == NULL)
    {
        ctx->m_ok = false;
        return false;   /* 中断遍历，由调用方统一清理 */
    }

    strcpy(path, filepath);
    ctx->m_paths[ctx->m_count++] = path;
    return true;
}

WOORT_NODISCARD size_t woort_vfs_get_all_paths(
    /* OPTIONAL */ char*** out_paths)
{
    _woort_rwspinlock_read_lock(&s_vfs_lock);

    size_t count = _woort_hashmap_size(&s_vfs_entries);

    if (out_paths == NULL)
    {
        _woort_rwspinlock_read_unlock(&s_vfs_lock);
        return count;
    }

    /* 多留一格放结尾的 NULL */
    char** paths = (char**)calloc(count + 1, sizeof(char*));
    if (paths == NULL)
    {
        _woort_rwspinlock_read_unlock(&s_vfs_lock);
        return 0;
    }

    _woort_VfsGetAllPathsContext_t ctx;
    ctx.m_paths = paths;
    ctx.m_count = 0;
    ctx.m_ok = true;
    (void)_woort_hashmap_foreach(&s_vfs_entries, _vfs_get_all_paths_foreach, &ctx);

    _woort_rwspinlock_read_unlock(&s_vfs_lock);

    if (!ctx.m_ok)
    {
        for (size_t i = 0; i < ctx.m_count; ++i)
            free(paths[i]);

        free(paths);
        return 0;
    }

    *out_paths = paths;
    return ctx.m_count;
}

WOORT_NODISCARD bool woort_fs_is_file_readable(/* OPTIONAL */ const char* path)
{
    if (path == NULL || path[0] == '\0')
        return false;

    FILE* f = fopen(path, "rb");
    if (f == NULL)
        return false;

    fclose(f);
    return true;
}

/* ================================================================
 *  Path resolution
 * ================================================================ */

 /*
 Walk through a list of search directories and try to resolve filepath.
 For each directory, try both virtual and real file lookups.
 */
WOORT_NODISCARD static bool _vfs_try_search_dir(
    const char* filepath,
    const char* search_dir,
    /* OPTIONAL */ char** out_resolved_path)
{
    assert(search_dir != NULL);

    if (search_dir[0] == '\0')
        return false;

    /* Build: search_dir + "/" + filepath */
    size_t dir_len = strlen(search_dir);
    size_t fn_len = strlen(filepath);
    size_t total = dir_len + 1 + fn_len + 1;
    char* candidate = (char*)malloc(total);
    if (candidate == NULL)
        return false;

    memcpy(candidate, search_dir, dir_len);
    candidate[dir_len] = '/';
    memcpy(candidate + dir_len + 1, filepath, fn_len + 1);

    if (woort_vfs_is_virtual_uri(candidate))
    {
        if (woort_vfs_exists(candidate))
        {
            if (out_resolved_path != NULL)
                *out_resolved_path = candidate;
            else
                free(candidate);
            return true;
        }
    }
    else
    {
        if (woort_fs_is_file_readable(candidate))
        {
            if (out_resolved_path != NULL)
                *out_resolved_path = candidate;
            else
                free(candidate);
            return true;
        }
    }

    free(candidate);
    return false;
}

WOORT_NODISCARD bool woort_vfs_resolve_path(
    const char* filepath,
    /* OPTIONAL */ const char* const* search_dirs,
    size_t search_dir_count,
    /* OPTIONAL */ char** out_resolved_path)
{
    assert(filepath != NULL);

    /* 0) If the filepath itself is a virtual URI, return it as-is */
    if (woort_vfs_is_virtual_uri(filepath))
    {
        char* copy = (char*)malloc(strlen(filepath) + 1);
        if (copy == NULL)
            return false;
        strcpy(copy, filepath);
        woort_normalize_path(copy);

        if (out_resolved_path != NULL)
            *out_resolved_path = copy;
        else
            free(copy);
        return true;
    }

    /* 1) Search through caller-supplied search directories (import chain) */
    if (search_dirs != NULL && search_dir_count > 0)
    {
        for (size_t i = 0; i < search_dir_count; ++i)
        {
            if (_vfs_try_search_dir(filepath, search_dirs[i], out_resolved_path))
            {
                if (out_resolved_path != NULL)
                    woort_normalize_path(*out_resolved_path);
                return true;
            }
        }
    }

    /* 2) Try: work_path + "/" + filepath */
    {
        size_t work_need = woort_work_path(NULL, 0) + 1;
        if (work_need > 1)
        {
            char* work = (char*)malloc(work_need);
            if (work != NULL)
            {
                (void)woort_work_path(work, work_need);
                bool found = _vfs_try_search_dir(filepath, work, out_resolved_path);
                free(work);
                if (found)
                {
                    if (out_resolved_path != NULL)
                        woort_normalize_path(*out_resolved_path);
                    return true;
                }
            }
        }
    }

    /* 3) Try: exe_path + "/" + filepath */
    {
        size_t exe_need = woort_exe_path(NULL, 0) + 1;
        if (exe_need > 1)
        {
            char* exe = (char*)malloc(exe_need);
            if (exe != NULL)
            {
                (void)woort_exe_path(exe, exe_need);
                bool found = _vfs_try_search_dir(filepath, exe, out_resolved_path);
                free(exe);
                if (found)
                {
                    if (out_resolved_path != NULL)
                        woort_normalize_path(*out_resolved_path);
                    return true;
                }
            }
        }
    }

    /* 4) Try: filepath as-is */
    if (woort_fs_is_file_readable(filepath))
    {
        if (out_resolved_path == NULL)
            return true;

        char* copy = (char*)malloc(strlen(filepath) + 1);
        if (copy == NULL)
            return false;   /* OOM：不能报告成功却留下未设置的输出 */

        strcpy(copy, filepath);
        woort_normalize_path(copy);
        *out_resolved_path = copy;
        return true;
    }

    /* 5) Try: WOORT_VFS_SCHEME + filepath (VFS lookup without scheme prefix) */
    {
        size_t scheme_len = WOORT_VFS_SCHEME_LEN;
        size_t fn_len = strlen(filepath);
        char* vfs_path = (char*)malloc(scheme_len + fn_len + 1);
        if (vfs_path != NULL)
        {
            memcpy(vfs_path, WOORT_VFS_SCHEME, scheme_len);
            memcpy(vfs_path + scheme_len, filepath, fn_len + 1);

            if (woort_vfs_exists(vfs_path))
            {
                woort_normalize_path(vfs_path);

                if (out_resolved_path != NULL)
                    *out_resolved_path = vfs_path;
                else
                    free(vfs_path);
                return true;
            }

            free(vfs_path);
        }
    }

    return false;
}

/* ================================================================
 *  Streaming virtual file handle
 * ================================================================ */

 /*
 Platform-specific 64-bit seek/tell wrappers so the vfile API
 can handle large files portably.
 */
#if defined(WOORT_COMPILER_MSVC)
#   define _WOORT_VFILE_FSEEK _fseeki64
#   define _WOORT_VFILE_FTELL _ftelli64
#else
#   define _WOORT_VFILE_FSEEK fseeko
#   define _WOORT_VFILE_FTELL ftello
#endif

WOORT_NODISCARD bool woort_vfile_open_reader(
    /* OPTIONAL */ const void* buf,
    size_t buflen,
    woort_VFile** out_file)
{
    assert(out_file != NULL);

    woort_VFile* file = (woort_VFile*)calloc(1, sizeof(woort_VFile));
    if (file == NULL)
        return false;

    file->m_type = WOORT_VFILE_TYPE_READER;
    file->m_reader.m_data = buf;
    file->m_reader.m_size = buflen;
    file->m_reader.m_pos = 0;

    *out_file = file;
    return true;
}

WOORT_NODISCARD bool woort_vfile_open(
    const char* filepath,
    woort_VFile** out_file)
{
    assert(filepath != NULL && out_file != NULL);

    woort_VFile* file = (woort_VFile*)calloc(1, sizeof(woort_VFile));
    if (file == NULL)
        return false;

    if (woort_vfs_is_virtual_uri(filepath))
    {
        file->m_type = WOORT_VFILE_TYPE_VIRTUAL;

        woort_VFSEntry_t* entry = NULL;
        if (!_vfs_open(filepath, &entry))
        {
            free(file);
            return false;
        }

        file->m_virtual.m_entry = entry;
        file->m_virtual.m_pos = 0;
    }
    else
    {
        file->m_type = WOORT_VFILE_TYPE_REAL;
        file->m_real_file = fopen(filepath, "rb");
        if (file->m_real_file == NULL)
        {
            free(file);
            return false;
        }
    }

    *out_file = file;
    return true;
}

WOORT_NODISCARD size_t woort_vfile_read(
    woort_VFile* file,
    /* OPTIONAL: size == 0 */ void* buffer,
    size_t size)
{
    size_t total_read = 0;
    assert(file != NULL && (buffer != NULL || size == 0));

    if (size == 0)
        return 0;

    if (file->m_type == WOORT_VFILE_TYPE_VIRTUAL)
    {
        const size_t available = file->m_virtual.m_entry->m_data_length - file->m_virtual.m_pos;
        const size_t to_read = (size < available) ? size : available;

        memcpy(buffer, file->m_virtual.m_entry->m_data + file->m_virtual.m_pos, to_read);

        file->m_virtual.m_pos += to_read;
        total_read = to_read;
    }
    else if (file->m_type == WOORT_VFILE_TYPE_READER)
    {
        const size_t available = file->m_reader.m_size - file->m_reader.m_pos;
        const size_t to_read = (size < available) ? size : available;

        memcpy(buffer, (const char*)file->m_reader.m_data + file->m_reader.m_pos, to_read);

        file->m_reader.m_pos += to_read;
        total_read = to_read;
    }
    else
        total_read = fread(buffer, 1, size, file->m_real_file);

    return total_read;
}

WOORT_NODISCARD bool woort_vfile_seek(
    woort_VFile* file,
    int64_t offset,
    int whence)
{
    assert(file != NULL);

    if (file->m_type == WOORT_VFILE_TYPE_VIRTUAL)
    {
        int64_t new_pos;

        switch (whence)
        {
        case SEEK_SET:
            new_pos = offset;
            break;
        case SEEK_CUR:
            new_pos = (int64_t)file->m_virtual.m_pos + offset;
            break;
        case SEEK_END:
            new_pos = (int64_t)file->m_virtual.m_entry->m_data_length + offset;
            break;
        default:
            return false;
        }

        if (new_pos < 0)
            return false;

        file->m_virtual.m_pos = (new_pos > (int64_t)file->m_virtual.m_entry->m_data_length)
            ? file->m_virtual.m_entry->m_data_length
            : (size_t)new_pos;

        return true;
    }

    if (file->m_type == WOORT_VFILE_TYPE_READER)
    {
        int64_t new_pos;

        switch (whence)
        {
        case SEEK_SET:
            new_pos = offset;
            break;
        case SEEK_CUR:
            new_pos = (int64_t)file->m_reader.m_pos + offset;
            break;
        case SEEK_END:
            new_pos = (int64_t)file->m_reader.m_size + offset;
            break;
        default:
            return false;
        }

        if (new_pos < 0)
            return false;

        file->m_reader.m_pos = (new_pos > (int64_t)file->m_reader.m_size)
            ? file->m_reader.m_size
            : (size_t)new_pos;

        return true;
    }

    return _WOORT_VFILE_FSEEK(file->m_real_file, offset, whence) == 0;
}

WOORT_NODISCARD int64_t woort_vfile_tell(woort_VFile* file)
{
    assert(file != NULL);

    if (file->m_type == WOORT_VFILE_TYPE_VIRTUAL)
        return (int64_t)file->m_virtual.m_pos;

    if (file->m_type == WOORT_VFILE_TYPE_READER)
        return (int64_t)file->m_reader.m_pos;

    return (int64_t)_WOORT_VFILE_FTELL(file->m_real_file);
}

WOORT_NODISCARD int64_t woort_vfile_size(woort_VFile* file)
{
    assert(file != NULL);

    if (file->m_type == WOORT_VFILE_TYPE_VIRTUAL)
        return (int64_t)file->m_virtual.m_entry->m_data_length;

    if (file->m_type == WOORT_VFILE_TYPE_READER)
        return (int64_t)file->m_reader.m_size;

    {
        int64_t saved = _WOORT_VFILE_FTELL(file->m_real_file);
        if (saved < 0)
            return -1;

        if (_WOORT_VFILE_FSEEK(file->m_real_file, 0, SEEK_END) != 0)
            return -1;

        int64_t size = _WOORT_VFILE_FTELL(file->m_real_file);

        (void)_WOORT_VFILE_FSEEK(file->m_real_file, saved, SEEK_SET);

        return size;
    }
}

void woort_vfile_close(woort_VFile* file)
{
    assert(file != NULL);

    if (file->m_type == WOORT_VFILE_TYPE_VIRTUAL)
        _vfs_close(file->m_virtual.m_entry);
    else if (file->m_type == WOORT_VFILE_TYPE_REAL)
        fclose(file->m_real_file);
    /* WOORT_VFILE_TYPE_READER: external buffer, nothing to free */

    free(file);
}

#undef _WOORT_VFILE_FSEEK
#undef _WOORT_VFILE_FTELL
