#include "rule_runtime.h"

#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_random.h"
#include "esp_log.h"
#endif


static size_t build_gpio_observers(const rule_runtime_t *runtime, const automation_config_t *config,
                                   trigger_gpio_t observers[RULE_MAX_RULES])
{
    size_t count = 0;
    for (size_t i = 0; i < config->rule_count; ++i) {
        const automation_rule_t *rule = &config->rules[i];
        if (!rule->enabled || !rule_source_is_gpio(rule->when.source)) continue;

        size_t slot = 0;
        while (slot < count && (observers[slot].source != rule->when.source ||
               !rule_gpio_config_equal(&observers[slot].config, &rule->when.gpio))) {
            ++slot;
        }
        if (slot == count) {
            observers[count++] = (trigger_gpio_t){
                .enabled = true,
                .source = rule->when.source,
                .config = rule->when.gpio,
            };
            for (size_t j = 0; j < runtime->gpio_trigger_count; ++j) {
                const trigger_gpio_t *old = &runtime->gpio_triggers[j];
                if (old->enabled && old->source == rule->when.source &&
                    rule_gpio_config_equal(&old->config, &rule->when.gpio)) {
                    observers[slot] = *old;
                    break;
                }
            }
        }

        /* A newly attached level rule needs a debounced reading even if its
         * shared observer was already stable. Edge rules wait for a new edge. */
        if (rule->when.source == RULE_SOURCE_GPIO_DIGITAL && observers[slot].has_sample) {
            const automation_rule_t *old = rule_engine_get_rule_by_id(&runtime->engine, rule->id);
            if (old == NULL || !automation_rule_same_trigger(old, rule)) observers[slot].initial_pending = true;
        }
    }
    return count;
}

static uint64_t gpio_observer_pins(const trigger_gpio_t *observers, size_t count)
{
    uint64_t pins = 0;
    for (size_t i = 0; i < count; ++i) pins |= UINT64_C(1) << observers[i].config.pin;
    return pins;
}

static bool prepare_gpio_pins(const rule_runtime_t *runtime, const trigger_gpio_t *next, size_t count,
                              uint64_t *touched)
{
    for (size_t i = 0; i < count; ++i) {
        const rule_gpio_config_t *config = &next[i].config;
        const uint64_t bit = UINT64_C(1) << config->pin;
        if ((*touched & bit) != 0) continue;

        bool already_configured = false;
        for (size_t j = 0; j < runtime->gpio_trigger_count; ++j) {
            const trigger_gpio_t *old = &runtime->gpio_triggers[j];
            if (old->enabled && old->config.pin == config->pin && old->config.active_low == config->active_low) {
                already_configured = true;
                break;
            }
        }
        if (already_configured) continue;
        *touched |= bit;
        if (!trigger_gpio_configure_pin(config)) return false;
    }
    return true;
}

static void release_gpio_pins(const trigger_gpio_t *observers, size_t count, uint64_t pins)
{
    for (size_t i = 0; i < count; ++i) {
        const int pin = observers[i].config.pin;
        const uint64_t bit = UINT64_C(1) << pin;
        if ((pins & bit) == 0) continue;
        trigger_gpio_release_pin(pin);
        pins &= ~bit;
    }
}

static void restore_gpio_pins(rule_runtime_t *runtime, uint64_t pins)
{
    for (size_t i = 0; i < runtime->gpio_trigger_count; ++i) {
        trigger_gpio_t *observer = &runtime->gpio_triggers[i];
        const int pin = observer->config.pin;
        const uint64_t bit = UINT64_C(1) << pin;
        if ((pins & bit) == 0) continue;
        pins &= ~bit;
        if (trigger_gpio_configure_pin(&observer->config)) continue;

#ifdef ESP_PLATFORM
        ESP_LOGE("RULE_RUNTIME", "Could not restore GPIO %d after configuration failed", pin);
#endif
        for (size_t j = 0; j < runtime->gpio_trigger_count; ++j) {
            if (runtime->gpio_triggers[j].config.pin == pin) runtime->gpio_triggers[j].enabled = false;
        }
        for (size_t j = 0; j < runtime->engine.config.rule_count; ++j) {
            const rule_condition_t *when = &runtime->engine.config.rules[j].when;
            if (rule_source_is_gpio(when->source) && when->gpio.pin == pin)
                runtime->engine.state[j].observations[0] = (rule_condition_state_t){0};
        }
    }
}

static bool runtime_fact_sink(const trigger_fact_t *fact, void *user_ctx)
{
    rule_runtime_t *runtime = (rule_runtime_t *)user_ctx;
    if (runtime == NULL || fact == NULL) {
        return false;
    }
    (void)rule_runtime_process_fact(runtime, fact);
    return true;
}

bool rule_runtime_init(rule_runtime_t *runtime, const automation_config_t *config)
{
    if (runtime == NULL) {
        return false;
    }
    memset(runtime, 0, sizeof(*runtime));
    atomic_init(&runtime->hardware_busy, false);
#ifdef ESP_PLATFORM
    runtime->config_revision = esp_random();
#endif
    if (runtime->config_revision == 0) runtime->config_revision = 1;
    automation_config_t *defaults = NULL;
    if (config == NULL) {
        defaults = malloc(sizeof(*defaults));
        if (defaults == NULL) {
            return false;
        }
        automation_config_set_defaults(defaults);
        config = defaults;
    }
    if (!rule_engine_init(&runtime->engine, config)) {
        free(defaults);
        return false;
    }
    if (!action_dispatcher_start(&runtime->dispatcher)) {
        free(defaults);
        return false;
    }
    trigger_adapter_init(&runtime->trigger_adapter, runtime_fact_sink, runtime);
    hardware_fact_service_config_t hw_cfg;
    hardware_fact_service_config_for_rules(&hw_cfg, config);
    (void)hardware_fact_service_init(&runtime->hardware_facts, &runtime->trigger_adapter, &hw_cfg);
    const size_t count = build_gpio_observers(runtime, config, runtime->gpio_triggers);
    uint64_t touched = 0;
    if (!prepare_gpio_pins(runtime, runtime->gpio_triggers, count, &touched)) {
        release_gpio_pins(runtime->gpio_triggers, count, touched);
        action_dispatcher_stop(&runtime->dispatcher);
        hardware_fact_service_deinit(&runtime->hardware_facts);
        free(defaults);
        return false;
    }
    runtime->gpio_trigger_count = count;
    free(defaults);
    return true;
}

bool rule_runtime_replace_config_with_commit(rule_runtime_t *runtime, const automation_config_t *config,
                                            rule_config_commit_cb_t commit, void *ctx)
{
    if (runtime == NULL || config == NULL || !automation_config_validate(config, NULL, 0)) {
        return false;
    }
    hardware_fact_service_config_t hw_cfg;
    hardware_fact_service_config_for_rules(&hw_cfg, config);
    const hardware_fact_service_config_t old = runtime->hardware_facts.config;
    const bool hardware_changed = old.enable_battery != hw_cfg.enable_battery || old.enable_usb_power != hw_cfg.enable_usb_power ||
        old.enable_bmi270 != hw_cfg.enable_bmi270 || old.enable_adc != hw_cfg.enable_adc || old.adc_gpio_mask != hw_cfg.adc_gpio_mask;
    /* If a sensor transaction is in progress, reject and let the caller retry
     * without making rule input wait for an I2C timeout. */
    if (hardware_changed && atomic_exchange(&runtime->hardware_busy, true)) return false;

    trigger_gpio_t next[RULE_MAX_RULES] = {0};
    const size_t count = build_gpio_observers(runtime, config, next);
    const uint64_t old_pins = gpio_observer_pins(runtime->gpio_triggers, runtime->gpio_trigger_count);
    const uint64_t new_pins = gpio_observer_pins(next, count);
    const bool adc_suspended = hardware_changed && (runtime->hardware_facts.adc.gpio_mask & new_pins) != 0;
    if (adc_suspended) hardware_fact_service_suspend_adc(&runtime->hardware_facts);

    uint64_t touched = 0;
    if (!prepare_gpio_pins(runtime, next, count, &touched) || (commit != NULL && !commit(config, ctx))) {
        release_gpio_pins(next, count, touched & ~old_pins);
        restore_gpio_pins(runtime, touched & old_pins);
        if (adc_suspended) hardware_fact_service_reconfigure(&runtime->hardware_facts, &old);
        if (hardware_changed) atomic_store(&runtime->hardware_busy, false);
        return false;
    }

    release_gpio_pins(runtime->gpio_triggers, runtime->gpio_trigger_count, old_pins & ~new_pins);
    if (hardware_changed) hardware_fact_service_reconfigure(&runtime->hardware_facts, &hw_cfg);
    /* The same validated snapshot was passed to the persistence callback. */
    const bool replaced = rule_engine_replace_config(&runtime->engine, config);
    if (!replaced) {
        if (hardware_changed) atomic_store(&runtime->hardware_busy, false);
        return false;
    }
    if (++runtime->config_revision == 0) runtime->config_revision = 1;
    memcpy(runtime->gpio_triggers, next, sizeof(next));
    runtime->gpio_trigger_count = count;
    if (hardware_changed) atomic_store(&runtime->hardware_busy, false);
    return true;
}

void rule_runtime_set_ble_sender(rule_runtime_t *runtime, action_dispatcher_send_cb_t cb, void *ctx)
{
    if (runtime == NULL) {
        return;
    }
    action_dispatcher_set_ble_sender(&runtime->dispatcher, cb, ctx);
}

void rule_runtime_set_http_sender(rule_runtime_t *runtime, action_dispatcher_send_cb_t cb, void *ctx)
{
    if (runtime == NULL) {
        return;
    }
    action_dispatcher_set_http_sender(&runtime->dispatcher, cb, ctx);
}

void rule_runtime_set_ir_sender(rule_runtime_t *runtime, action_dispatcher_send_cb_t cb, void *ctx)
{
    if (runtime == NULL) {
        return;
    }
    action_dispatcher_set_ir_sender(&runtime->dispatcher, cb, ctx);
}

void rule_runtime_set_local_ui_sender(rule_runtime_t *runtime, action_dispatcher_send_cb_t cb, void *ctx)
{
    if (runtime == NULL) {
        return;
    }
    action_dispatcher_set_local_ui_sender(&runtime->dispatcher, cb, ctx);
}

void rule_runtime_set_speaker_sender(rule_runtime_t *runtime, action_dispatcher_send_cb_t cb, void *ctx)
{
    if (runtime == NULL) {
        return;
    }
    action_dispatcher_set_speaker_sender(&runtime->dispatcher, cb, ctx);
}

static bool runtime_action_sink(const rule_event_batch_t *batch, void *ctx)
{
    rule_runtime_t *runtime = ctx;
    if (action_enqueue_batch(&runtime->dispatcher, batch)) return true;
    runtime->enqueue_errors += batch->event_count;
    return false;
}

size_t rule_runtime_process_fact(rule_runtime_t *runtime, const trigger_fact_t *fact)
{
    if (runtime == NULL || fact == NULL) return 0;
    runtime->last_event_count = rule_engine_process_fact_to_sink(&runtime->engine, fact, runtime_action_sink, runtime);
    return runtime->last_event_count;
}

size_t rule_runtime_tick(rule_runtime_t *runtime, uint32_t uptime_ms)
{
    if (runtime == NULL) return 0;
    const size_t count = rule_engine_tick_to_sink(&runtime->engine, uptime_ms, runtime_action_sink, runtime);
#ifndef ESP_PLATFORM
    (void)action_dispatcher_process_all(&runtime->dispatcher);
#endif
    return count;
}

size_t rule_runtime_process_metrics(rule_runtime_t *runtime, const audio_level_metrics_t *metrics, uint32_t uptime_ms)
{
    if (runtime == NULL) {
        return 0;
    }
    const size_t emitted = trigger_emit_sound_facts(&runtime->trigger_adapter, metrics, uptime_ms);
#ifndef ESP_PLATFORM
    (void)action_dispatcher_process_all(&runtime->dispatcher);
#endif
    return emitted;
}

size_t rule_runtime_process_button_event(rule_runtime_t *runtime, button_state_event_t event, uint32_t uptime_ms)
{
    if (runtime == NULL) {
        return 0;
    }
    const size_t emitted = trigger_emit_button_event(&runtime->trigger_adapter, event, uptime_ms);
#ifndef ESP_PLATFORM
    (void)action_dispatcher_process_all(&runtime->dispatcher);
#endif
    return emitted;
}

size_t rule_runtime_poll_gpio(rule_runtime_t *runtime, uint32_t uptime_ms)
{
    if (runtime == NULL) {
        return 0;
    }
    size_t emitted = 0;
    for (size_t i = 0; i < runtime->gpio_trigger_count; ++i) {
        emitted += trigger_gpio_poll(&runtime->gpio_triggers[i], &runtime->trigger_adapter, uptime_ms);
    }
#ifndef ESP_PLATFORM
    (void)action_dispatcher_process_all(&runtime->dispatcher);
#endif
    return emitted;
}


static bool collect_hardware_fact(const trigger_fact_t *fact, void *ctx)
{
    rule_hardware_samples_t *samples = ctx;
    if (samples->count == RULE_HARDWARE_FACTS_MAX) return false;
    samples->facts[samples->count++] = *fact;
    return true;
}

void rule_runtime_collect_hardware(rule_runtime_t *runtime, uint32_t uptime_ms, rule_hardware_samples_t *samples)
{
    samples->count = 0;
    if (atomic_exchange(&runtime->hardware_busy, true)) return;
    trigger_adapter_t collector;
    trigger_adapter_init(&collector, collect_hardware_fact, samples);
    (void)hardware_fact_service_poll_to(&runtime->hardware_facts, &collector, uptime_ms);
    atomic_store(&runtime->hardware_busy, false);
}

size_t rule_runtime_poll_hardware(rule_runtime_t *runtime, uint32_t uptime_ms)
{
    if (runtime == NULL) {
        return 0;
    }
    size_t emitted = hardware_fact_service_poll(&runtime->hardware_facts, uptime_ms);
#ifndef ESP_PLATFORM
    (void)action_dispatcher_process_all(&runtime->dispatcher);
#endif
    return emitted;
}

size_t rule_runtime_process_actions(rule_runtime_t *runtime)
{
    if (runtime == NULL) {
        return 0;
    }
    return action_dispatcher_process_all(&runtime->dispatcher);
}

action_result_t rule_runtime_get_last_action_result(const rule_runtime_t *runtime)
{
    if (runtime == NULL) {
        return action_dispatcher_get_last_result(NULL);
    }
    return action_dispatcher_get_last_result(&runtime->dispatcher);
}

bool rule_runtime_replace_config(rule_runtime_t *runtime, const automation_config_t *config)
{
    return rule_runtime_replace_config_with_commit(runtime, config, NULL, NULL);
}
