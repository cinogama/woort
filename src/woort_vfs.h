#pragma once

/*
woort_vfs.h - Virtual File System internal header

Manages a global registry of virtual files that can be embedded
at runtime.  The public API is declared in woort.h; the bootup /
shutdown hooks are called by woort.c.
*/

#include "woort.h"
#include "woort_atomic.h"
#include "woort_spin.h"

#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

#define WOORT_VFS_SCHEME      "woovf://"
#define WOORT_VFS_SCHEME_LEN  8

typedef struct woort_VFSEntry_t
{
    /* OPTIONAL */ char*        m_filepath;       /* owned copy of the key      */
    bool                        m_enable_modify;  /* can be overwritten         */
    size_t                      m_data_length;    /* length of m_data           */
    /* OPTIONAL */ char*        m_data;           /* owned copy of file content */
    woort_AtomicUInt64_t          m_refcount;       /* reference count            */
} woort_VFSEntry_t;

typedef enum woort_VFileType_t
{
    WOORT_VFILE_TYPE_REAL    = 0,
    WOORT_VFILE_TYPE_VIRTUAL = 1,
    WOORT_VFILE_TYPE_READER  = 2   /* external buffer, not owned */
} woort_VFileType_t;

struct woort_VFile
{
    woort_VFileType_t m_type;
    union
    {
        FILE* m_real_file;
        struct
        {
            woort_VFSEntry_t* m_entry;        /* borrowed VFS entry, released on close */
            size_t      m_pos;              /* current read position                 */
        } m_virtual;
        struct
        {
            const void* m_data;             /* external buffer, not owned */
            size_t                  m_size; /* total size in bytes         */
            size_t                  m_pos;  /* current read position       */
        } m_reader;
    };
};

void _woort_vfs_bootup(void);
void _woort_vfs_shutdown(void);
