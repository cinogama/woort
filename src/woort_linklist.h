#pragma once

/*
woort_linklist.h
*/

#include "woort_diagnosis.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef struct woort_LinkListNode_t
{
    /* OPTIONAL */ struct woort_LinkListNode_t* m_prev;
    /* OPTIONAL */ struct woort_LinkListNode_t* m_next;

    _Alignas(8)
        char m_storage[];

} woort_LinkListNode_t;

typedef struct woort_LinkList_t
{
    /* OPTIONAL */ woort_LinkListNode_t* m_head;
    /* OPTIONAL */ woort_LinkListNode_t* m_tail;

    size_t m_element_size;

} woort_LinkList_t;

void _woort_linklist_init(woort_LinkList_t* list, size_t storage_size);
void _woort_linklist_deinit(const woort_LinkList_t* list);

WOORT_NODISCARD bool _woort_linklist_emplace_back(woort_LinkList_t* list, void** out_storage);
WOORT_NODISCARD bool _woort_linklist_push_back(woort_LinkList_t* list, const void* data);

WOORT_NODISCARD bool _woort_linklist_emplace_front(woort_LinkList_t* list, void** out_storage);
WOORT_NODISCARD bool _woort_linklist_push_front(woort_LinkList_t* list, const void* data);

WOORT_NODISCARD bool _woort_linklist_front(woort_LinkList_t* list, void** out_storage);
WOORT_NODISCARD bool _woort_linklist_back(woort_LinkList_t* list, void** out_storage);

WOORT_NODISCARD bool _woort_linklist_pop_front(woort_LinkList_t* list);
WOORT_NODISCARD bool _woort_linklist_pop_back(woort_LinkList_t* list);

void _woort_linklist_clear(woort_LinkList_t* list);

WOORT_NODISCARD bool _woort_linklist_index(const woort_LinkList_t* list, size_t index, void** out_storage);
void _woort_linklist_erase(woort_LinkList_t* list, void* storage);

WOORT_NODISCARD /* OPTIONAL */ void* _woort_linklist_iter(const woort_LinkList_t* list);
WOORT_NODISCARD /* OPTIONAL */ void* _woort_linklist_next(void* iterator);
