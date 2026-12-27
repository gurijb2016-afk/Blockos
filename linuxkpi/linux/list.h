/* BlockOS LinuxKPI: intrusive doubly linked list, same API as Linux <linux/list.h>. */
#pragma once
#include "types.h"

struct list_head { struct list_head* next; struct list_head* prev; };
#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) struct list_head name = LIST_HEAD_INIT(name)

static inline void INIT_LIST_HEAD(struct list_head* list) { list->next = list; list->prev = list; }
static inline void __list_add(struct list_head* n, struct list_head* prev, struct list_head* next)
{ next->prev = n; n->next = next; n->prev = prev; prev->next = n; }
static inline void list_add(struct list_head* n, struct list_head* head) { __list_add(n, head, head->next); }
static inline void list_add_tail(struct list_head* n, struct list_head* head) { __list_add(n, head->prev, head); }
static inline void __list_del(struct list_head* prev, struct list_head* next) { next->prev = prev; prev->next = next; }
static inline void list_del(struct list_head* e) { __list_del(e->prev, e->next); e->next = e; e->prev = e; }
static inline void list_del_init(struct list_head* e) { list_del(e); }
static inline int list_empty(const struct list_head* h) { return h->next == h; }

#define container_of(ptr, type, member) \
    ((type*)((char*)(ptr) - __builtin_offsetof(type, member)))
#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_first_entry(ptr, type, member) list_entry((ptr)->next, type, member)
#define list_for_each(pos, head) for (pos = (head)->next; pos != (head); pos = pos->next)
#define list_for_each_safe(pos, n, head) \
    for (pos = (head)->next, n = pos->next; pos != (head); pos = n, n = pos->next)
#define list_for_each_entry(pos, head, member) \
    for (pos = list_entry((head)->next, __typeof__(*pos), member); \
         &pos->member != (head); \
         pos = list_entry(pos->member.next, __typeof__(*pos), member))
#define list_for_each_entry_safe(pos, n, head, member) \
    for (pos = list_entry((head)->next, __typeof__(*pos), member), \
         n = list_entry(pos->member.next, __typeof__(*pos), member); \
         &pos->member != (head); \
         pos = n, n = list_entry(n->member.next, __typeof__(*n), member))
