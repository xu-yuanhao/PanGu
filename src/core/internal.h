#ifndef PANGU_CORE_INTERNAL_H
#define PANGU_CORE_INTERNAL_H
#include <pangu/core/state.h>
#include <pangu/core/clock.h>
typedef struct pangu_subscription pangu_subscription;
typedef struct pangu_history {
    size_t count, refs;
    int has_custom;
    void (*release)(struct pangu_history *);
} pangu_history;
void pangu_release_history(pangu_core *);
struct pangu_core {
    pangu_history *history;
    /* Optional index pin (end=0) or append reservation. */
    int (*share_index)(const pangu_core *, size_t end);
    pangu_allocator memory;
    pangu_message **messages;
    size_t count, capacity;
    int running, cancelled;
    pangu_model_config state_model;
    void *state_model_storage;
    pangu_thinking_level state_thinking;
    pangu_tool *state_tools;
    size_t state_tool_count;
    const pangu_loop_config *active_config;
    pangu_slice active_api_key;
    pangu_request_fn default_request;
    void *default_request_ctx;
    pangu_core *queues[2];
    pangu_queue_mode queue_modes[2];
    pangu_message **held_messages;
    size_t held_count, held_capacity;
    pangu_queue_kind held_kind;
    pangu_message **prepared_messages;
    size_t prepared_count,prepared_capacity;
    pangu_subscription *subscriptions, *subscription_tail;
    uint64_t next_subscription;
    unsigned dispatch_depth;
    const pangu_message *streaming;
    pangu_slice error;
    void *retained_error; /* replace_messages-owned diagnostic */
    pangu_slice failure_detail; /* owned, current run only */
    void *active_tool_tasks;
    size_t active_tool_count;
    size_t tool_scan_count;
    pangu_core *tool_baseline;
};
pangu_status pangu_core_append_internal(pangu_core *, const pangu_message *);
/* Each successful copy or pin owns one immutable reference. Pin only
 * messages from the shared allocator, on their single owner thread.
 * Drop after the last use, including on draft rollback. NULL drop is safe. */
pangu_status pangu_shared_copy(const pangu_message *, const pangu_message **);
pangu_status pangu_shared_pin(const pangu_message *);
void pangu_shared_drop(const pangu_message *);
pangu_status pangu_core_create_shared(pangu_core **);
pangu_status pangu_core_retain_shared(pangu_core *, const pangu_message *);
/* Private receiver scratch only. cached is the initialized first content
 * payload in the pool's still-owned spare allocation, or an empty slice. */
pangu_status pangu_message_copy_internal(pangu_allocator, const pangu_message *, pangu_slice, int, pangu_message **);
pangu_status pangu_core_append_snapshot(pangu_core *, const pangu_message *, pangu_slice cached, int known_prefix);
pangu_status pangu_core_move_prefix(pangu_core *, pangu_core *, size_t);
void pangu_core_dispatch(pangu_core *, const pangu_event *);
void pangu_core_state_destroy(pangu_core *);
void pangu_core_state_init(pangu_core *);
static inline pangu_tool_declaration pangu_declaration(const pangu_tool *t) {
    return (pangu_tool_declaration){.name=t->name,.description=t->description,
        .schema_json=t->schema_json,.has_constrained_sampling=t->has_constrained_sampling,
        .constrained_sampling=t->constrained_sampling,.sampling=t->sampling};
}
pangu_status pangu_core_declare_tools(pangu_core *,pangu_core *,const pangu_tool *,size_t);
pangu_status pangu_core_validate_json(pangu_core *,pangu_slice,int require_object);
#endif
