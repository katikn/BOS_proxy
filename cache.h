#ifndef PROXY_CACHE_H
#define PROXY_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

enum { CACHE_MAX_RESPONSE = 16 * 1024 * 1024 };

struct cache_entry;

struct cache_entry *cache_acquire(const char *key, bool *start_download);
void cache_release(struct cache_entry *entry);

bool cache_append(struct cache_entry *entry, const void *data, size_t count);
void cache_stop_reuse(struct cache_entry *entry);
void cache_finish(struct cache_entry *entry, bool success);

ssize_t cache_read(struct cache_entry *entry, size_t offset, void *buffer, size_t capacity);

#endif
