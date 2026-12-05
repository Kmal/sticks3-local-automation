#pragma once

#include "capability_registry.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t sequence;
    uint32_t uptime_ms;
    uint32_t rule_id;
    rule_source_t source;
    rule_action_type_t action;
    rule_action_t action_config;
    rule_value_t measured_value;
    uint32_t fire_count;
    char rule_name[RULE_NAME_MAX];
} rule_event_t;

typedef struct {
    bool condition_true;
    bool fired_while_true;
    bool pending_pulse;
    bool has_last_fact;
    uint32_t satisfied_since_ms;
    uint32_t last_fact_ms;
    rule_value_t last_value;
} rule_condition_state_t;

typedef struct {
    /* Slot zero for a single source. Wildcard ADC rules use one slot per pin. */
    rule_condition_state_t observations[RULE_ADC_CHANNEL_COUNT];
    bool has_last_fire;
    uint32_t last_fire_ms;
    uint32_t fire_count;
} rule_state_t;

typedef struct {
    automation_config_t config;
    rule_state_t state[RULE_MAX_RULES];
    uint32_t next_event_sequence;
} rule_engine_t;

/* Admit all actions together. Rejected pulses are discarded; levels can retry. */
typedef struct {
    size_t event_count;
    rule_event_t events[RULE_MAX_ACTIONS_PER_RULE];
} rule_event_batch_t;

typedef bool (*rule_event_batch_sink_t)(const rule_event_batch_t *batch, void *ctx);

bool rule_engine_init(rule_engine_t *engine, const automation_config_t *config);
bool rule_engine_replace_config(rule_engine_t *engine, const automation_config_t *config);
size_t rule_engine_process_fact(rule_engine_t *engine, const trigger_fact_t *fact, rule_event_t *events, size_t max_events);
size_t rule_engine_process_fact_to_sink(rule_engine_t *engine, const trigger_fact_t *fact,
                                      rule_event_batch_sink_t sink, void *ctx);
size_t rule_engine_tick_to_sink(rule_engine_t *engine, uint32_t uptime_ms,
                              rule_event_batch_sink_t sink, void *ctx);
const automation_rule_t *rule_engine_get_rule_by_id(const rule_engine_t *engine, uint32_t rule_id);
void rule_engine_invalidate_source(rule_engine_t *engine, rule_source_t source);

size_t rule_engine_process_fact_with_sink(rule_engine_t *engine, const trigger_fact_t *fact, rule_event_batch_sink_t sink, void *ctx);
