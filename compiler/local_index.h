#ifndef FORGE_LOCAL_INDEX_H
#define FORGE_LOCAL_INDEX_H

#include "common.h"
#include <stddef.h>

typedef struct { size_t hash; size_t next; } ForgeLocalEntry;

/* A private index for a binding stack. Store indices, never pointers into its
 * reallocating owner. Cached hashes support rehash and LIFO removal; names
 * and other binding state remain in the owner. Push/pop mirror each change. */
typedef struct {
    ForgeLocalEntry *entries;
    size_t *heads;
    size_t capacity, buckets, count, probes;
    bool active;
} ForgeLocalIndex;

static inline size_t forge_local_hash(ForgeStr name) {
    uint64_t hash = UINT64_C(14695981039346656037);
    /* Match forge_str_eq's length + strncmp equality even for embedded NULs. */
    for (size_t i = 0; i < name.len && name.data[i]; i++) {
        hash ^= (unsigned char)name.data[i];
        hash *= UINT64_C(1099511628211);
    }
    return (size_t)((hash ^ (uint64_t)name.len) * UINT64_C(1099511628211));
}

static inline ForgeStr forge_local_name_at(const void *bindings, size_t stride, size_t slot) {
    ForgeStr name;
    memcpy(&name, (const char *)bindings + slot * stride, sizeof(name));
    return name;
}

static inline size_t forge_local_capacity(ForgeLocalIndex *index, size_t count) {
    size_t maximum = SIZE_MAX / sizeof(*index->entries);
    size_t head_maximum = SIZE_MAX / sizeof(*index->heads) / 2;
    if (maximum > head_maximum) maximum = head_maximum;
    size_t capacity = 32;
    if (capacity > maximum) forge_die("too many indexed locals");
    while (capacity < count) {
        if (capacity > maximum / 2) forge_die("too many indexed locals");
        capacity *= 2;
    }
    if (capacity > index->capacity) {
        void *entries = realloc(index->entries, capacity * sizeof(*index->entries));
        if (!entries) forge_die("out of memory");
        index->entries = entries;
        void *heads = realloc(index->heads, capacity * 2 * sizeof(*index->heads));
        if (!heads) forge_die("out of memory");
        index->heads = heads;
        index->capacity = capacity;
    }
    return capacity;
}

static inline void forge_local_rehash(ForgeLocalIndex *index, size_t buckets) {
    index->buckets = buckets;
    memset(index->heads, 0, buckets * sizeof(*index->heads));
    for (size_t i = 0; i < index->count; i++) {
        size_t bucket = index->entries[i].hash & (buckets - 1);
        index->entries[i].next = index->heads[bucket];
        index->heads[bucket] = i + 1;
    }
}

static inline void forge_local_push(ForgeLocalIndex *index, ForgeStr name) {
    if (index->count == SIZE_MAX) forge_die("too many indexed locals");
    if (index->active) {
        if (index->count == index->buckets / 2) {
            size_t capacity = forge_local_capacity(index, index->count + 1);
            forge_local_rehash(index, capacity * 2);
        }
        size_t hash = forge_local_hash(name);
        size_t bucket = hash & (index->buckets - 1);
        index->entries[index->count] = (ForgeLocalEntry){hash, index->heads[bucket]};
        index->heads[bucket] = index->count + 1;
    }
    index->count++;
}

static inline void forge_local_truncate(ForgeLocalIndex *index, size_t count) {
    if (count > index->count) forge_die("local index scope mismatch");
    if (!count) {
        index->active = false;
        index->probes = 0;
    }
    if (index->active) {
        while (index->count > count) {
            size_t i = --index->count;
            size_t bucket = index->entries[i].hash & (index->buckets - 1);
            if (index->heads[bucket] != i + 1) forge_die("local index scope mismatch");
            index->heads[bucket] = index->entries[i].next;
        }
    } else index->count = count;
}

/* Bindings are a contiguous array with ForgeStr as the first member. memcpy
 * avoids alignment/aliasing assumptions; the owner's actual stride is supplied.
 * Search slots [first, count). SIZE_MAX represents a miss. */
static inline size_t forge_local_find_since(ForgeLocalIndex *index, const void *bindings,
                                            size_t count, size_t stride, ForgeStr name, size_t first) {
    if (count != index->count || first > count) forge_die("local index scope mismatch");
    if (first == count) return SIZE_MAX;
    if (stride < sizeof(ForgeStr) || count > SIZE_MAX / stride)
        forge_die("invalid indexed local storage");
    if (!index->active && count > 32 && index->probes / 4 >= count) {
        size_t capacity = forge_local_capacity(index, count);
        for (size_t i = 0; i < count; i++)
            index->entries[i].hash = forge_local_hash(forge_local_name_at(bindings, stride, i));
        forge_local_rehash(index, capacity * 2);
        index->active = true;
    }
    if (index->active) {
        size_t hash = forge_local_hash(name);
        size_t bucket = hash & (index->buckets - 1);
        /* Links strictly decrease: ascending insertion gives latest-name wins
         * and bounds even a deliberately colliding chain by active count. */
        for (size_t slot = index->heads[bucket]; slot > first; slot = index->entries[slot - 1].next)
            if (index->entries[slot - 1].hash == hash &&
                forge_str_eq(forge_local_name_at(bindings, stride, slot - 1), name)) return slot - 1;
        return SIZE_MAX;
    }
    size_t found = SIZE_MAX, probes = 0;
    for (size_t i = count; i > first; i--) {
        ForgeStr candidate = forge_local_name_at(bindings, stride, i - 1);
        probes++;
        if (forge_str_eq(candidate, name)) { found = i - 1; break; }
    }
    if (count > 32)
        index->probes = probes > SIZE_MAX - index->probes ? SIZE_MAX : index->probes + probes;
    return found;
}

static inline size_t forge_local_find(ForgeLocalIndex *index, const void *bindings,
                                      size_t count, size_t stride, ForgeStr name) {
    return forge_local_find_since(index, bindings, count, stride, name, 0);
}

static inline void forge_local_free(ForgeLocalIndex *index) {
    free(index->entries);
    free(index->heads);
    *index = (ForgeLocalIndex){0};
}

#endif
