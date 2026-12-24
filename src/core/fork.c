/* Opt-in, single-owner-thread transcript forks. Keep the extra allocation
 * header out of ordinary Core instances and the standalone text executable. */
#include "internal.h"
#include <stdlib.h>
#include <string.h>

typedef union {
    struct { size_t refs, high; };
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned char padding[2 * sizeof(void *)];
#else
    max_align_t alignment;
#endif
} shared_block;

static void *shared_alloc(void *ctx, size_t bytes) {
    (void)ctx;
    if (bytes > SIZE_MAX - sizeof(shared_block)) return NULL;
    shared_block *block = malloc(sizeof(*block) + bytes);
    if (!block) return NULL;
    block->refs = 1;
    block->high = 0;
    return block + 1;
}

static void shared_free(void *ctx, void *ptr) {
    (void)ctx;
    if (!ptr) return;
    shared_block *block = (shared_block *)ptr - 1;
    if (!--block->refs) free(block);
}

/* Owners have independent visible lengths. One branch can extend the
 * common tail in place. A competing writer must detach before overwriting
 * any slot another branch may still read, even after clear or rollback. */
static int share_index(const pangu_core *c, size_t end) {
    shared_block *b = (shared_block *)c->messages - 1;
    if (!end) {
        if (b->refs == SIZE_MAX) return 0;
        ++b->refs;
        if (b->high < c->count) b->high = c->count;
    } else {
        if (b->refs > 1 && c->count < b->high) return 0;
        b->high = end;
    }
    return 1;
}

/* Each group owns its predecessor and 64 message references. Only the
 * ungrouped tail requires individual retains on subsequent forks. */
enum { GROUP_SIZE=64 };
typedef struct {
    pangu_history base;
    pangu_history *previous;
    pangu_message *items[GROUP_SIZE];
} history_group;

static void release_groups(pangu_history *h) {
    while (h && !--h->refs) {
        history_group *g=(history_group *)h;
        h=g->previous;
        for (size_t i=0;i<GROUP_SIZE;++i) shared_free(NULL,g->items[i]);
        free(g);
    }
}

pangu_status pangu_core_fork_messages(const pangu_core *src, pangu_core **out) {
    if (!out) return PANGU_INVALID;
    *out = NULL;
    if (!src) return PANGU_INVALID;
    if (src->running) return PANGU_BUSY;
    pangu_core_config config = {.allocator = {NULL, shared_alloc, shared_free}};
    pangu_core *dst = NULL;
    pangu_status status = pangu_core_create(&config, &dst);
    if (status != PANGU_OK) return status;
    dst->share_index = share_index;
    if (src->share_index == share_index && src->count) {
        if (!share_index(src,0)) goto exhausted;
        dst->messages = src->messages;
        dst->capacity = src->capacity;
        if (src->history) {
            if (src->history->refs==SIZE_MAX) goto exhausted;
            dst->history=src->history;
            ++dst->history->refs;
            dst->count=dst->history->count;
        }
        for (size_t i = dst->count; i < src->count; ++i) {
            shared_block *block = (shared_block *)src->messages[i] - 1;
            if (block->refs == SIZE_MAX) goto exhausted;
            ++block->refs;
            if (++dst->count % GROUP_SIZE == 0) {
                history_group *g=malloc(sizeof(*g));
                if (!g) goto exhausted;
                g->previous=dst->history;
                g->base=(pangu_history){dst->count,1,
                    g->previous && g->previous->has_custom,release_groups};
                memcpy(g->items,dst->messages+dst->count-GROUP_SIZE,sizeof(g->items));
                for (size_t j=0;j<GROUP_SIZE;++j)
                    if (g->items[j]->role==PANGU_CUSTOM) g->base.has_custom=1;
                dst->history=&g->base;
            }
        }
    } else {
        for (size_t i = 0; i < src->count; ++i) {
            status = pangu_core_append(dst, src->messages[i]);
            if (status != PANGU_OK) goto fail;
        }
    }
    *out = dst;
    return PANGU_OK;
exhausted:
    status = PANGU_NOMEM;
fail:
    pangu_core_destroy(dst);
    return status;
}
