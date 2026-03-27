#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define APEX_MAX_ORDER 8u
#define APEX_HASHMAP_CAPACITY (1u << 20)
#define APEX_HASHMAP_MAX_LOAD ((APEX_HASHMAP_CAPACITY * 7u) / 10u)
#define APEX_MAX_CONTEXTS 850000u
#define APEX_MAX_CONTEXT_SYMBOLS 32u
#define APEX_HASHMAP_EMPTY UINT64_C(0xFFFFFFFFFFFFFFFF)
#define APEX_CONTEXT_TOTAL_LIMIT 4096u
#define APEX_FREQ_FP_BITS 16u
#define APEX_FREQ_FP_ONE (1u << APEX_FREQ_FP_BITS)
#define APEX_FREQ_FLOOR 1u
#define APEX_QUANT_DEN_MAX 4352u

#define APEX_ANS_SCALE_BITS 15u
#define APEX_ANS_TOTAL (1u << APEX_ANS_SCALE_BITS)
#define APEX_RANS_BYTE_L (1u << 23)

#pragma pack(push, 1)
typedef struct {
    uint64_t fingerprint;
    uint32_t context_index;
} ApexHashSlot;

typedef struct {
    uint8_t symbol;
    uint8_t count;
} ApexSymbolCount;

typedef struct {
    uint64_t fingerprint;
    uint8_t order;
    uint8_t bytes[APEX_MAX_ORDER];
    uint16_t total;
    uint8_t entry_count;
    uint8_t reserved0;
    uint16_t prefix_counts[APEX_MAX_CONTEXT_SYMBOLS];
    uint8_t symbol_to_entry[256];
    uint64_t entry_mask[4];
    uint64_t overflow_mask[4];
    ApexSymbolCount entries[APEX_MAX_CONTEXT_SYMBOLS];
} ApexContext;

typedef struct {
    uint16_t start;
    uint16_t freq;
} ApexSymbolStat;
#pragma pack(pop)

typedef struct {
    ApexHashSlot *slots;
    uint32_t used;
} ApexHashMap;

typedef struct {
    ApexHashMap map;
    ApexContext *contexts;
    uint32_t context_count;
    size_t pool_bytes;
} ApexPPMModel;

typedef struct {
    clock_t total;
    clock_t predict;
    clock_t update;
    clock_t quantize;
    clock_t rans_encode;
    clock_t rans_renorm;
    clock_t setup;
    clock_t output_copy;
} ApexCompressProfile;

typedef struct {
    uint64_t lookups;
    uint64_t backoff_entry_visits;
    uint64_t levels_before_symbol;
    uint64_t postprocess_symbol_visits;
} ApexDirectStatProfile;

static uint32_t apex_recip_q32[APEX_QUANT_DEN_MAX + 1u];
static int apex_recip_q32_ready = 0;

static uint64_t
apex_mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return x;
}

static uint64_t
apex_context_fingerprint(uint8_t order, const uint8_t *bytes)
{
    uint64_t hash = UINT64_C(1469598103934665603);
    uint8_t i;

    hash ^= (uint64_t)(order + 1u);
    hash *= UINT64_C(1099511628211);
    for (i = 0; i < order; ++i) {
        hash ^= (uint64_t)bytes[i];
        hash *= UINT64_C(1099511628211);
    }
    return apex_mix64(hash);
}

static void
apex_init_reciprocals(void)
{
    uint32_t i;

    if (apex_recip_q32_ready) {
        return;
    }

    apex_recip_q32[0] = 0u;
    for (i = 1u; i <= APEX_QUANT_DEN_MAX; ++i) {
        apex_recip_q32[i] = (uint32_t)((UINT64_C(1) << 32) / i);
    }
    apex_recip_q32_ready = 1;
}

static uint32_t
apex_mul_div_q32(uint64_t value, uint32_t denominator)
{
    if (denominator == 1u) {
        return (uint32_t)value;
    }
    return (uint32_t)((value * apex_recip_q32[denominator]) >> 32);
}

static int
apex_hashmap_init(ApexHashMap *map)
{
    uint32_t i;

    map->slots = (ApexHashSlot *)PyMem_RawMalloc(sizeof(ApexHashSlot) * APEX_HASHMAP_CAPACITY);
    if (map->slots == NULL) {
        PyErr_NoMemory();
        return 0;
    }

    map->used = 0;
    for (i = 0; i < APEX_HASHMAP_CAPACITY; ++i) {
        map->slots[i].fingerprint = APEX_HASHMAP_EMPTY;
        map->slots[i].context_index = 0u;
    }
    return 1;
}

static void
apex_hashmap_free(ApexHashMap *map)
{
    if (map->slots != NULL) {
        PyMem_RawFree(map->slots);
        map->slots = NULL;
    }
    map->used = 0u;
}

static int
apex_context_matches(
    const ApexContext *context,
    uint64_t fingerprint,
    uint8_t order,
    const uint8_t *bytes
)
{
    if (context->fingerprint != fingerprint || context->order != order) {
        return 0;
    }
    if (order == 0u) {
        return 1;
    }
    return memcmp(context->bytes, bytes, order) == 0;
}

static void
apex_context_set_mask(uint64_t mask[4], uint8_t symbol)
{
    mask[symbol >> 6] |= (UINT64_C(1) << (symbol & 63u));
}

static int
apex_context_mask_has(const uint64_t mask[4], uint8_t symbol)
{
    return (mask[symbol >> 6] & (UINT64_C(1) << (symbol & 63u))) != 0u;
}

static uint32_t
apex_popcount64(uint64_t value)
{
#if defined(_MSC_VER)
    return (uint32_t)__popcnt64(value);
#else
    return (uint32_t)__builtin_popcountll(value);
#endif
}

static uint32_t
apex_ctz64(uint64_t value)
{
#if defined(_MSC_VER)
    unsigned long index;
    _BitScanForward64(&index, value);
    return (uint32_t)index;
#else
    return (uint32_t)__builtin_ctzll(value);
#endif
}

static uint32_t
apex_mask_popcount256(const uint64_t mask[4])
{
    return apex_popcount64(mask[0]) +
           apex_popcount64(mask[1]) +
           apex_popcount64(mask[2]) +
           apex_popcount64(mask[3]);
}

static uint32_t
apex_mask_popcount_before_symbol(const uint64_t mask[4], uint8_t symbol)
{
    uint32_t full_words = (uint32_t)(symbol >> 6);
    uint32_t bit_index = (uint32_t)(symbol & 63u);
    uint32_t total = 0u;
    uint32_t i;

    for (i = 0; i < full_words; ++i) {
        total += apex_popcount64(mask[i]);
    }
    if (bit_index > 0u && full_words < 4u) {
        uint64_t partial = mask[full_words] & ((UINT64_C(1) << bit_index) - 1u);
        total += apex_popcount64(partial);
    }
    return total;
}

static uint32_t
apex_context_lower_bound(const ApexContext *context, uint8_t symbol)
{
    uint32_t left = 0u;
    uint32_t right = context->entry_count;

    while (left < right) {
        uint32_t mid = left + ((right - left) >> 1);
        if (context->entries[mid].symbol < symbol) {
            left = mid + 1u;
        } else {
            right = mid;
        }
    }
    return left;
}

static void
apex_context_rebuild_prefix(ApexContext *context)
{
    uint32_t i;
    uint32_t total = 0u;

    memset(context->entry_mask, 0, sizeof(context->entry_mask));
    memset(context->symbol_to_entry, 0, sizeof(context->symbol_to_entry));

    for (i = 0; i < context->entry_count; ++i) {
        total += context->entries[i].count;
        context->prefix_counts[i] = (uint16_t)total;
        context->symbol_to_entry[context->entries[i].symbol] = (uint8_t)(i + 1u);
        apex_context_set_mask(context->entry_mask, context->entries[i].symbol);
    }
    context->total = (uint16_t)total;
}

static int
apex_hashmap_find_slot(
    const ApexPPMModel *model,
    uint64_t fingerprint,
    uint8_t order,
    const uint8_t *bytes,
    uint32_t *slot_index_out,
    uint32_t *context_index_out
)
{
    uint32_t index;
    uint32_t probe;

    index = (uint32_t)(fingerprint & (APEX_HASHMAP_CAPACITY - 1u));
    for (probe = 0; probe < APEX_HASHMAP_CAPACITY; ++probe) {
        const ApexHashSlot *slot = &model->map.slots[index];
        if (slot->fingerprint == APEX_HASHMAP_EMPTY) {
            *slot_index_out = index;
            *context_index_out = UINT32_MAX;
            return 1;
        }
        if (slot->fingerprint == fingerprint) {
            const ApexContext *context = &model->contexts[slot->context_index];
            if (apex_context_matches(context, fingerprint, order, bytes)) {
                *slot_index_out = index;
                *context_index_out = slot->context_index;
                return 1;
            }
        }
        index = (index + 1u) & (APEX_HASHMAP_CAPACITY - 1u);
    }
    return 0;
}

static int
apex_model_init(ApexPPMModel *model)
{
    model->map.slots = NULL;
    model->contexts = NULL;
    model->context_count = 0u;
    model->pool_bytes = 0u;

    if (!apex_hashmap_init(&model->map)) {
        return 0;
    }

    model->contexts = (ApexContext *)PyMem_RawMalloc(sizeof(ApexContext) * APEX_MAX_CONTEXTS);
    if (model->contexts == NULL) {
        apex_hashmap_free(&model->map);
        PyErr_NoMemory();
        return 0;
    }

    memset(model->contexts, 0, sizeof(ApexContext) * APEX_MAX_CONTEXTS);
    model->pool_bytes = sizeof(ApexHashSlot) * APEX_HASHMAP_CAPACITY;
    model->pool_bytes += sizeof(ApexContext) * APEX_MAX_CONTEXTS;
    return 1;
}

static void
apex_model_free(ApexPPMModel *model)
{
    if (model->contexts != NULL) {
        PyMem_RawFree(model->contexts);
        model->contexts = NULL;
    }
    apex_hashmap_free(&model->map);
    model->context_count = 0u;
    model->pool_bytes = 0u;
}

static ApexContext *
apex_model_get_or_create_context(
    ApexPPMModel *model,
    uint8_t order,
    const uint8_t *bytes
)
{
    uint64_t fingerprint;
    uint32_t slot_index;
    uint32_t context_index;

    if (model->map.used >= APEX_HASHMAP_MAX_LOAD || model->context_count >= APEX_MAX_CONTEXTS) {
        return NULL;
    }

    fingerprint = apex_context_fingerprint(order, bytes);
    if (!apex_hashmap_find_slot(model, fingerprint, order, bytes, &slot_index, &context_index)) {
        PyErr_SetString(PyExc_RuntimeError, "hash map probe failed");
        return NULL;
    }

    if (context_index != UINT32_MAX) {
        return &model->contexts[context_index];
    }

    context_index = model->context_count;
    model->context_count += 1u;
    model->map.slots[slot_index].fingerprint = fingerprint;
    model->map.slots[slot_index].context_index = context_index;
    model->map.used += 1u;

    model->contexts[context_index].fingerprint = fingerprint;
    model->contexts[context_index].order = order;
    if (order > 0u) {
        memcpy(model->contexts[context_index].bytes, bytes, order);
    }
    model->contexts[context_index].total = 0u;
    model->contexts[context_index].entry_count = 0u;
    model->contexts[context_index].reserved0 = 0u;
    memset(model->contexts[context_index].prefix_counts, 0, sizeof(model->contexts[context_index].prefix_counts));
    memset(model->contexts[context_index].symbol_to_entry, 0, sizeof(model->contexts[context_index].symbol_to_entry));
    memset(model->contexts[context_index].entry_mask, 0, sizeof(model->contexts[context_index].entry_mask));
    memset(model->contexts[context_index].overflow_mask, 0, sizeof(model->contexts[context_index].overflow_mask));
    memset(model->contexts[context_index].entries, 0, sizeof(model->contexts[context_index].entries));
    return &model->contexts[context_index];
}

static const ApexContext *
apex_model_get_context(
    const ApexPPMModel *model,
    uint8_t order,
    const uint8_t *bytes
)
{
    uint64_t fingerprint;
    uint32_t slot_index;
    uint32_t context_index;

    fingerprint = apex_context_fingerprint(order, bytes);
    if (!apex_hashmap_find_slot(model, fingerprint, order, bytes, &slot_index, &context_index)) {
        return NULL;
    }
    if (context_index == UINT32_MAX) {
        return NULL;
    }
    return &model->contexts[context_index];
}

static void
apex_context_rescale(ApexContext *context)
{
    uint32_t i;

    for (i = 0; i < context->entry_count; ++i) {
        uint8_t count = context->entries[i].count;
        if (count > 1u) {
            count = (uint8_t)((count + 1u) >> 1);
            context->entries[i].count = count;
        }
    }
    apex_context_rebuild_prefix(context);
}

static int
apex_context_find_entry(const ApexContext *context, uint8_t symbol)
{
    uint8_t slot = context->symbol_to_entry[symbol];
    return slot ? (int)(slot - 1u) : -1;
}

static void
apex_context_note_overflow_symbol(ApexContext *context, uint8_t symbol)
{
    if (apex_context_mask_has(context->overflow_mask, symbol) ||
        apex_context_mask_has(context->entry_mask, symbol)) {
        return;
    }
    apex_context_set_mask(context->overflow_mask, symbol);
}

static void
apex_context_increment(ApexContext *context, uint8_t symbol)
{
    int entry_index = apex_context_find_entry(context, symbol);

    if (context->total >= APEX_CONTEXT_TOTAL_LIMIT ||
        (entry_index >= 0 && context->entries[entry_index].count == 255u)) {
        apex_context_rescale(context);
        entry_index = apex_context_find_entry(context, symbol);
    }

    if (entry_index >= 0) {
        if (context->entries[entry_index].count < 255u) {
            context->entries[entry_index].count += 1u;
            context->total += 1u;
            while ((uint32_t)entry_index < context->entry_count) {
                context->prefix_counts[entry_index] += 1u;
                entry_index += 1;
            }
        }
        return;
    }

    if (context->entry_count < APEX_MAX_CONTEXT_SYMBOLS) {
        uint32_t insert_pos = 0u;
        uint32_t i;
        while (insert_pos < context->entry_count &&
               context->entries[insert_pos].symbol < symbol) {
            insert_pos += 1u;
        }
        for (i = context->entry_count; i > insert_pos; --i) {
            context->entries[i] = context->entries[i - 1u];
        }
        context->entries[insert_pos].symbol = symbol;
        context->entries[insert_pos].count = 1u;
        context->entry_count += 1u;
        apex_context_rebuild_prefix(context);
        context->overflow_mask[symbol >> 6] &= ~(UINT64_C(1) << (symbol & 63u));
        return;
    }

    apex_context_note_overflow_symbol(context, symbol);
}

static void
apex_extract_context_bytes(
    const uint8_t *history,
    uint8_t history_len,
    uint8_t order,
    uint8_t *out
)
{
    if (order == 0u) {
        return;
    }
    memcpy(out, history + (history_len - order), order);
}

static void
apex_history_push(uint8_t *history, uint8_t *history_len, uint8_t symbol)
{
    if (*history_len < APEX_MAX_ORDER) {
        history[*history_len] = symbol;
        *history_len += 1u;
    } else {
        memmove(history, history + 1, APEX_MAX_ORDER - 1u);
        history[APEX_MAX_ORDER - 1u] = symbol;
    }
}

static void
apex_ppm_update(
    ApexPPMModel *model,
    const uint8_t *history,
    uint8_t history_len,
    uint8_t symbol
)
{
    uint8_t order;
    uint8_t context_bytes[APEX_MAX_ORDER];

    for (order = 0u; order <= history_len; ++order) {
        ApexContext *context;

        apex_extract_context_bytes(history, history_len, order, context_bytes);
        context = apex_model_get_or_create_context(model, order, context_bytes);
        if (context == NULL) {
            if (PyErr_Occurred()) {
                return;
            }
            continue;
        }
        apex_context_increment(context, symbol);
    }
}

static void
apex_ppm_predict(
    const ApexPPMModel *model,
    const uint8_t *history,
    uint8_t history_len,
    double probabilities[256]
)
{
    uint8_t excluded[256];
    double remaining = 1.0;
    int order;
    uint32_t i;

    memset(probabilities, 0, sizeof(double) * 256u);
    memset(excluded, 0, sizeof(excluded));

    for (order = (int)history_len; order >= 0; --order) {
        uint8_t context_bytes[APEX_MAX_ORDER];
        const ApexContext *context;
        uint32_t visible_total = 0u;
        uint32_t unique_visible = 0u;
        uint32_t excluded_count = 0u;
        uint32_t overflow_visible = 0u;

        apex_extract_context_bytes(history, history_len, (uint8_t)order, context_bytes);
        context = apex_model_get_context(model, (uint8_t)order, context_bytes);
        if (context == NULL || context->total == 0u) {
            continue;
        }

        for (i = 0; i < context->entry_count; ++i) {
            if (!excluded[context->entries[i].symbol]) {
                visible_total += context->entries[i].count;
                unique_visible += 1u;
            }
        }

        for (i = 0; i < 256u; ++i) {
            if (excluded[i]) {
                excluded_count += 1u;
            }
        }

        for (i = 0; i < 256u; ++i) {
            if (!excluded[i] && apex_context_mask_has(context->overflow_mask, (uint8_t)i)) {
                overflow_visible += 1u;
            }
        }

        if (visible_total == 0u) {
            continue;
        }

        {
            double denominator = (double)(visible_total + unique_visible + overflow_visible);
            double symbol_mass_scale = remaining / denominator;
            double escape_mass = remaining * ((double)(unique_visible + overflow_visible) / denominator);

            for (i = 0; i < context->entry_count; ++i) {
                uint8_t symbol = context->entries[i].symbol;
                uint8_t count = context->entries[i].count;
                if (!excluded[symbol]) {
                    probabilities[symbol] += symbol_mass_scale * (double)count;
                    excluded[symbol] = 1u;
                }
            }

            remaining = escape_mass;
            if (remaining <= 1e-15) {
                break;
            }
        }
    }

    if (remaining > 0.0) {
        uint32_t unseen = 0u;
        for (i = 0; i < 256u; ++i) {
            if (!excluded[i]) {
                unseen += 1u;
            }
        }

        if (unseen == 0u) {
            probabilities[0] += remaining;
        } else {
            double uniform = remaining / (double)unseen;
            for (i = 0; i < 256u; ++i) {
                if (!excluded[i]) {
                    probabilities[i] += uniform;
                }
            }
        }
    }
}

static void
apex_ppm_build_frequencies(
    const ApexPPMModel *model,
    const uint8_t *history,
    uint8_t history_len,
    uint16_t frequencies[256],
    uint16_t cumulative[257]
)
{
    uint64_t excluded_mask[4];
    uint64_t remaining_fp;
    uint32_t total = 0u;
    uint32_t i;
    int order;

    memset(excluded_mask, 0, sizeof(excluded_mask));
    memset(frequencies, 0, sizeof(uint16_t) * 256u);

    remaining_fp = (uint64_t)(APEX_ANS_TOTAL - (256u * APEX_FREQ_FLOOR)) << APEX_FREQ_FP_BITS;

    for (order = (int)history_len; order >= 0; --order) {
        uint8_t context_bytes[APEX_MAX_ORDER];
        const ApexContext *context;
        uint32_t visible_total = 0u;
        uint32_t unique_visible = 0u;
        uint32_t overflow_visible = 0u;
        uint32_t denominator;
        uint32_t escape_count;

        apex_extract_context_bytes(history, history_len, (uint8_t)order, context_bytes);
        context = apex_model_get_context(model, (uint8_t)order, context_bytes);
        if (context == NULL || context->total == 0u) {
            continue;
        }

        {
            uint64_t excluded_here[4];
            uint32_t excluded_total = 0u;
            uint32_t excluded_unique;
            uint32_t word_index;

            excluded_here[0] = context->entry_mask[0] & excluded_mask[0];
            excluded_here[1] = context->entry_mask[1] & excluded_mask[1];
            excluded_here[2] = context->entry_mask[2] & excluded_mask[2];
            excluded_here[3] = context->entry_mask[3] & excluded_mask[3];
            excluded_unique = apex_mask_popcount256(excluded_here);

            for (word_index = 0u; word_index < 4u; ++word_index) {
                uint64_t bits = excluded_here[word_index];
                while (bits != 0u) {
                    uint32_t bit = apex_ctz64(bits);
                    uint8_t symbol = (uint8_t)((word_index << 6) + bit);
                    int entry_index = apex_context_find_entry(context, symbol);
                    if (entry_index >= 0) {
                        excluded_total += context->entries[entry_index].count;
                    }
                    bits &= (bits - 1u);
                }
            }
            visible_total = context->total - excluded_total;
            unique_visible = context->entry_count - excluded_unique;
        }

        overflow_visible =
            apex_popcount64(context->overflow_mask[0] & ~excluded_mask[0]) +
            apex_popcount64(context->overflow_mask[1] & ~excluded_mask[1]) +
            apex_popcount64(context->overflow_mask[2] & ~excluded_mask[2]) +
            apex_popcount64(context->overflow_mask[3] & ~excluded_mask[3]);

        if (visible_total == 0u) {
            excluded_mask[0] |= context->entry_mask[0];
            excluded_mask[1] |= context->entry_mask[1];
            excluded_mask[2] |= context->entry_mask[2];
            excluded_mask[3] |= context->entry_mask[3];
            continue;
        }

        denominator = visible_total + unique_visible + overflow_visible;
        escape_count = unique_visible + overflow_visible;

        {
            uint64_t explicit_mass_fp = apex_mul_div_q32(
                remaining_fp * (uint64_t)visible_total,
                denominator
            );
            uint32_t visible_prefix_count = 0u;
            uint32_t previous_extra = 0u;

            for (i = 0; i < context->entry_count; ++i) {
                uint8_t symbol = context->entries[i].symbol;
                if (!apex_context_mask_has(excluded_mask, symbol)) {
                    uint32_t cumulative_extra;
                    visible_prefix_count += context->entries[i].count;
                    cumulative_extra = apex_mul_div_q32(
                        explicit_mass_fp * (uint64_t)visible_prefix_count,
                        visible_total
                    ) >> APEX_FREQ_FP_BITS;
                    frequencies[symbol] = (uint16_t)(frequencies[symbol] + (cumulative_extra - previous_extra));
                    previous_extra = cumulative_extra;
                }
            }
        }

        excluded_mask[0] |= context->entry_mask[0];
        excluded_mask[1] |= context->entry_mask[1];
        excluded_mask[2] |= context->entry_mask[2];
        excluded_mask[3] |= context->entry_mask[3];

        remaining_fp = apex_mul_div_q32(remaining_fp * (uint64_t)escape_count, denominator);
        if (remaining_fp == 0u) {
            break;
        }
    }

    if (remaining_fp > 0u) {
        uint32_t unseen = 256u - apex_mask_popcount256(excluded_mask);

        if (unseen == 0u) {
            frequencies[0] = (uint16_t)(frequencies[0] + (remaining_fp >> APEX_FREQ_FP_BITS));
        } else {
            uint32_t running = 0u;
            uint32_t previous_extra = 0u;
            for (i = 0; i < 256u; ++i) {
                if (!apex_context_mask_has(excluded_mask, (uint8_t)i)) {
                    uint32_t cumulative_extra;
                    running += 1u;
                    cumulative_extra = apex_mul_div_q32(
                        remaining_fp * (uint64_t)running,
                        unseen
                    ) >> APEX_FREQ_FP_BITS;
                    frequencies[i] = (uint16_t)(frequencies[i] + (cumulative_extra - previous_extra));
                    previous_extra = cumulative_extra;
                }
            }
        }
    }

    for (i = 0u; i < 256u; ++i) {
        frequencies[i] = (uint16_t)(frequencies[i] + APEX_FREQ_FLOOR);
        total += frequencies[i];
    }

    while (total < APEX_ANS_TOTAL) {
        for (i = 0u; i < 256u; ++i) {
            if (total < APEX_ANS_TOTAL) {
                frequencies[i] += 1u;
                total += 1u;
            }
        }
    }

    cumulative[0] = 0u;
    for (i = 0u; i < 256u; ++i) {
        cumulative[i + 1u] = (uint16_t)(cumulative[i] + frequencies[i]);
    }
    cumulative[256] = (uint16_t)APEX_ANS_TOTAL;
}

static void
apex_sort_explicit_for_add(
    const uint8_t *symbols,
    const uint32_t *remainders,
    uint32_t count,
    uint32_t *order
)
{
    uint32_t i;

    for (i = 0; i < count; ++i) {
        uint32_t current = i;
        order[i] = i;
        while (current > 0u) {
            uint32_t left = order[current - 1u];
            uint32_t right = order[current];
            if (remainders[symbols[right]] > remainders[symbols[left]] ||
                (remainders[symbols[right]] == remainders[symbols[left]] &&
                 symbols[right] < symbols[left])) {
                uint32_t tmp = order[current - 1u];
                order[current - 1u] = order[current];
                order[current] = tmp;
                current -= 1u;
            } else {
                break;
            }
        }
    }
}

static void
apex_sort_explicit_for_sub(
    const uint8_t *symbols,
    const uint32_t *remainders,
    const uint16_t *base_extra,
    uint32_t count,
    uint32_t *order,
    uint32_t *eligible_count
)
{
    uint32_t i;

    *eligible_count = 0u;
    for (i = 0; i < count; ++i) {
        uint32_t current;
        if (base_extra[symbols[i]] == 0u) {
            continue;
        }
        order[*eligible_count] = i;
        current = *eligible_count;
        *eligible_count += 1u;

        while (current > 0u) {
            uint32_t left = order[current - 1u];
            uint32_t right = order[current];
            if (remainders[symbols[right]] < remainders[symbols[left]] ||
                (remainders[symbols[right]] == remainders[symbols[left]] &&
                 symbols[right] < symbols[left])) {
                uint32_t tmp = order[current - 1u];
                order[current - 1u] = order[current];
                order[current] = tmp;
                current -= 1u;
            } else {
                break;
            }
        }
    }
}

static uint32_t
apex_next_unseen_symbol(const uint8_t excluded[256], uint32_t current)
{
    while (current < 256u && excluded[current]) {
        current += 1u;
    }
    return current;
}

static void
apex_ppm_symbol_stat(
    const ApexPPMModel *model,
    const uint8_t *history,
    uint8_t history_len,
    uint8_t target_symbol,
    uint16_t *start_out,
    uint16_t *freq_out,
    ApexDirectStatProfile *profile
)
{
    uint64_t excluded_mask[4];
    uint64_t remaining_fp;
    uint32_t unseen_count = 0u;
    uint32_t base_total = 256u;
    uint32_t prefix_base;
    uint32_t prefix_extra_total = 0u;
    uint32_t target_extra_total = 0u;
    int order;
    uint32_t levels_processed = 0u;
    int target_found_level = 0;

    memset(excluded_mask, 0, sizeof(excluded_mask));

    if (profile != NULL) {
        profile->lookups += 1u;
    }

    remaining_fp = (uint64_t)(APEX_ANS_TOTAL - (256u * APEX_FREQ_FLOOR)) << APEX_FREQ_FP_BITS;

    for (order = (int)history_len; order >= 0; --order) {
        uint8_t context_bytes[APEX_MAX_ORDER];
        const ApexContext *context;
        uint32_t visible_total = 0u;
        uint32_t unique_visible = 0u;
        uint32_t overflow_visible = 0u;
        uint32_t denominator;
        uint32_t escape_count;

        apex_extract_context_bytes(history, history_len, (uint8_t)order, context_bytes);
        context = apex_model_get_context(model, (uint8_t)order, context_bytes);
        if (context == NULL || context->total == 0u) {
            continue;
        }
        levels_processed += 1u;
        {
            uint64_t excluded_here[4];
            uint32_t excluded_total = 0u;
            uint32_t excluded_less_target = 0u;
            uint32_t prefix_visible = 0u;
            uint32_t prefix_plus_target = 0u;
            int target_index = apex_context_find_entry(context, target_symbol);
            uint32_t lower_bound = apex_context_lower_bound(context, target_symbol);
            uint32_t excluded_unique;
            uint32_t word_index;
            int target_visible = (target_index >= 0) &&
                                 !apex_context_mask_has(excluded_mask, target_symbol);

            excluded_here[0] = context->entry_mask[0] & excluded_mask[0];
            excluded_here[1] = context->entry_mask[1] & excluded_mask[1];
            excluded_here[2] = context->entry_mask[2] & excluded_mask[2];
            excluded_here[3] = context->entry_mask[3] & excluded_mask[3];
            excluded_unique = apex_mask_popcount256(excluded_here);

            for (word_index = 0u; word_index < 4u; ++word_index) {
                uint64_t bits = excluded_here[word_index];
                while (bits != 0u) {
                    uint32_t bit = apex_ctz64(bits);
                    uint8_t symbol = (uint8_t)((word_index << 6) + bit);
                    int entry_index = apex_context_find_entry(context, symbol);
                    if (entry_index >= 0) {
                        uint32_t count = context->entries[entry_index].count;
                        excluded_total += count;
                        if (symbol < target_symbol) {
                            excluded_less_target += count;
                        }
                        if (profile != NULL) {
                            profile->backoff_entry_visits += 1u;
                        }
                    }
                    bits &= (bits - 1u);
                }
            }

            visible_total = context->total - excluded_total;
            unique_visible = context->entry_count - excluded_unique;

            overflow_visible =
                apex_popcount64(context->overflow_mask[0] & ~excluded_mask[0]) +
                apex_popcount64(context->overflow_mask[1] & ~excluded_mask[1]) +
                apex_popcount64(context->overflow_mask[2] & ~excluded_mask[2]) +
                apex_popcount64(context->overflow_mask[3] & ~excluded_mask[3]);

            if (visible_total == 0u) {
                excluded_mask[0] |= context->entry_mask[0];
                excluded_mask[1] |= context->entry_mask[1];
                excluded_mask[2] |= context->entry_mask[2];
                excluded_mask[3] |= context->entry_mask[3];
                continue;
            }

            if (lower_bound > 0u) {
                prefix_visible = context->prefix_counts[lower_bound - 1u];
                prefix_visible -= excluded_less_target;
            }

            denominator = visible_total + unique_visible + overflow_visible;
            escape_count = unique_visible + overflow_visible;

            {
                uint64_t explicit_mass_fp = apex_mul_div_q32(
                    remaining_fp * (uint64_t)visible_total,
                    denominator
                );
                uint32_t prefix_extra_before = 0u;
                uint32_t explicit_total_extra = apex_mul_div_q32(
                    explicit_mass_fp * (uint64_t)visible_total,
                    visible_total
                ) >> APEX_FREQ_FP_BITS;

                base_total += explicit_total_extra;

                if (lower_bound > 0u) {
                    prefix_visible = context->prefix_counts[lower_bound - 1u];
                    prefix_visible -= excluded_less_target;
                    prefix_extra_before = apex_mul_div_q32(
                        explicit_mass_fp * (uint64_t)prefix_visible,
                        visible_total
                    ) >> APEX_FREQ_FP_BITS;
                    prefix_extra_total += prefix_extra_before;
                }

                if (target_visible) {
                    uint32_t prefix_extra_after;
                    prefix_plus_target = prefix_visible + context->entries[target_index].count;
                    prefix_extra_after = apex_mul_div_q32(
                        explicit_mass_fp * (uint64_t)prefix_plus_target,
                        visible_total
                    ) >> APEX_FREQ_FP_BITS;
                    target_extra_total += (prefix_extra_after - prefix_extra_before);
                    if (!target_found_level) {
                        target_found_level = 1;
                        if (profile != NULL) {
                            profile->levels_before_symbol += levels_processed;
                        }
                    }
                }
            }
        }
        remaining_fp = apex_mul_div_q32(remaining_fp * (uint64_t)escape_count, denominator);
        excluded_mask[0] |= context->entry_mask[0];
        excluded_mask[1] |= context->entry_mask[1];
        excluded_mask[2] |= context->entry_mask[2];
        excluded_mask[3] |= context->entry_mask[3];
        if (remaining_fp == 0u) {
            break;
        }
    }

    if (!target_found_level && profile != NULL) {
        profile->levels_before_symbol += levels_processed;
    }

    unseen_count = 256u - apex_mask_popcount256(excluded_mask);
    if (unseen_count > 0u) {
        uint32_t unseen_before_target =
            (uint32_t)target_symbol - apex_mask_popcount_before_symbol(excluded_mask, target_symbol);
        uint32_t unseen_total_extra = apex_mul_div_q32(
            remaining_fp * (uint64_t)unseen_count,
            unseen_count
        ) >> APEX_FREQ_FP_BITS;
        uint32_t unseen_prefix_extra = apex_mul_div_q32(
            remaining_fp * (uint64_t)unseen_before_target,
            unseen_count
        ) >> APEX_FREQ_FP_BITS;
        prefix_extra_total += unseen_prefix_extra;
        if (!apex_context_mask_has(excluded_mask, target_symbol)) {
            uint32_t unseen_after_target = apex_mul_div_q32(
                remaining_fp * (uint64_t)(unseen_before_target + 1u),
                unseen_count
            ) >> APEX_FREQ_FP_BITS;
            target_extra_total += (unseen_after_target - unseen_prefix_extra);
        }
        base_total += unseen_total_extra;
    } else if (target_symbol == 0u) {
        uint32_t leftover_extra = (uint32_t)(remaining_fp >> APEX_FREQ_FP_BITS);
        target_extra_total += leftover_extra;
        base_total += leftover_extra;
    } else {
        base_total += (uint32_t)(remaining_fp >> APEX_FREQ_FP_BITS);
    }

    prefix_base = (uint32_t)target_symbol;
    if (profile != NULL) {
        profile->postprocess_symbol_visits += 0u;
    }
    prefix_base += prefix_extra_total;

    {
        uint32_t target_freq = 1u + target_extra_total;
        uint32_t leftover = (base_total < APEX_ANS_TOTAL) ? (APEX_ANS_TOTAL - base_total) : 0u;
        uint32_t prefix_adjust_add = (leftover < (uint32_t)target_symbol) ? leftover : (uint32_t)target_symbol;
        uint32_t target_adjust_add = (leftover > (uint32_t)target_symbol) ? 1u : 0u;

        *start_out = (uint16_t)(prefix_base + prefix_adjust_add);
        *freq_out = (uint16_t)(target_freq + target_adjust_add);
    }
}

static void
apex_quantize_probabilities(
    const double probabilities[256],
    uint16_t frequencies[256],
    uint16_t cumulative[257]
)
{
    double raw[256];
    uint32_t i;
    uint32_t total = 0u;

    for (i = 0u; i < 256u; ++i) {
        if (probabilities[i] <= 0.0) {
            raw[i] = 0.0;
            frequencies[i] = 0u;
            continue;
        }

        raw[i] = probabilities[i] * (double)APEX_ANS_TOTAL;
        frequencies[i] = (uint16_t)raw[i];
        if (frequencies[i] == 0u) {
            frequencies[i] = 1u;
        }
        total += frequencies[i];
    }

    while (total > APEX_ANS_TOTAL) {
        int best = -1;
        double best_score = -1e300;

        for (i = 0u; i < 256u; ++i) {
            if (frequencies[i] > 1u) {
                double score = (double)frequencies[i] - raw[i];
                if (score > best_score) {
                    best_score = score;
                    best = (int)i;
                }
            }
        }

        if (best < 0) {
            break;
        }
        frequencies[best] -= 1u;
        total -= 1u;
    }

    while (total < APEX_ANS_TOTAL) {
        int best = 0;
        double best_score = -1e300;

        for (i = 0u; i < 256u; ++i) {
            double score = raw[i] - (double)frequencies[i];
            if (score > best_score) {
                best_score = score;
                best = (int)i;
            }
        }

        frequencies[best] += 1u;
        total += 1u;
    }

    cumulative[0] = 0u;
    for (i = 0u; i < 256u; ++i) {
        cumulative[i + 1u] = (uint16_t)(cumulative[i] + frequencies[i]);
    }
    cumulative[256] = (uint16_t)APEX_ANS_TOTAL;
}

static uint32_t
apex_rans_renorm_threshold(uint32_t frequency)
{
    return ((APEX_RANS_BYTE_L >> APEX_ANS_SCALE_BITS) << 8) * frequency;
}

static uint32_t
apex_rans_encode_symbol(uint32_t state, uint16_t start, uint16_t frequency)
{
    return ((state / frequency) << APEX_ANS_SCALE_BITS) + (state % frequency) + start;
}

static uint32_t
apex_rans_decode_symbol(uint32_t state, uint16_t start, uint16_t frequency)
{
    uint32_t slot = state & (APEX_ANS_TOTAL - 1u);
    return frequency * (state >> APEX_ANS_SCALE_BITS) + slot - start;
}

static int
apex_output_grow(uint8_t **buffer_ptr, size_t *capacity_ptr, uint8_t **write_ptr)
{
    size_t old_capacity = *capacity_ptr;
    size_t used = (size_t)((*buffer_ptr + old_capacity) - *write_ptr);
    size_t new_capacity = old_capacity * 2u;
    uint8_t *new_buffer;

    if (new_capacity <= old_capacity) {
        PyErr_SetString(PyExc_OverflowError, "output buffer size overflow");
        return 0;
    }

    new_buffer = (uint8_t *)PyMem_RawMalloc(new_capacity);
    if (new_buffer == NULL) {
        PyErr_NoMemory();
        return 0;
    }

    memcpy(new_buffer + new_capacity - used, *write_ptr, used);
    PyMem_RawFree(*buffer_ptr);
    *buffer_ptr = new_buffer;
    *capacity_ptr = new_capacity;
    *write_ptr = new_buffer + new_capacity - used;
    return 1;
}

static int
apex_output_reserve(uint8_t **buffer_ptr, size_t *capacity_ptr, uint8_t **write_ptr, size_t needed)
{
    while ((size_t)(*write_ptr - *buffer_ptr) < needed) {
        if (!apex_output_grow(buffer_ptr, capacity_ptr, write_ptr)) {
            return 0;
        }
    }
    return 1;
}

static int
apex_build_symbol_stats(
    const uint8_t *data,
    Py_ssize_t length,
    ApexSymbolStat *stats,
    ApexPPMModel *model,
    ApexCompressProfile *profile
)
{
    uint8_t history[APEX_MAX_ORDER];
    uint8_t history_len = 0u;
    Py_ssize_t position;

    for (position = 0; position < length; ++position) {
        uint8_t symbol = data[position];
        clock_t section_start;

        section_start = clock();
        apex_ppm_symbol_stat(model, history, history_len, symbol, &stats[position].start, &stats[position].freq, NULL);
        if (profile != NULL) {
            profile->quantize += clock() - section_start;
        }

        section_start = clock();
        apex_ppm_update(model, history, history_len, symbol);
        if (profile != NULL) {
            profile->update += clock() - section_start;
        }
        if (PyErr_Occurred()) {
            return 0;
        }
        apex_history_push(history, &history_len, symbol);
    }

    return 1;
}

static PyObject *
apex_compress_bytes_impl(const uint8_t *data, Py_ssize_t length, ApexCompressProfile *profile)
{
    ApexPPMModel model;
    ApexSymbolStat *stats = NULL;
    uint8_t *output_buffer = NULL;
    uint8_t *write_ptr;
    size_t output_capacity;
    size_t payload_size;
    PyObject *result = NULL;
    uint32_t state = APEX_RANS_BYTE_L;
    Py_ssize_t position;
    char *result_bytes;
    clock_t total_start;
    clock_t section_start;

    if (profile != NULL) {
        memset(profile, 0, sizeof(*profile));
    }
    total_start = clock();
    apex_init_reciprocals();

    section_start = clock();
    if (!apex_model_init(&model)) {
        return NULL;
    }
    if (profile != NULL) {
        profile->setup += clock() - section_start;
    }

    section_start = clock();
    stats = (ApexSymbolStat *)PyMem_RawMalloc(sizeof(ApexSymbolStat) * (size_t)(length > 0 ? length : 1));
    if (stats == NULL) {
        apex_model_free(&model);
        PyErr_NoMemory();
        return NULL;
    }
    if (profile != NULL) {
        profile->setup += clock() - section_start;
    }

    if (!apex_build_symbol_stats(data, length, stats, &model, profile)) {
        PyMem_RawFree(stats);
        apex_model_free(&model);
        return NULL;
    }

    section_start = clock();
    output_capacity = (size_t)(length > 0 ? length : 1) + 65536u;
    output_buffer = (uint8_t *)PyMem_RawMalloc(output_capacity);
    if (output_buffer == NULL) {
        PyMem_RawFree(stats);
        apex_model_free(&model);
        PyErr_NoMemory();
        return NULL;
    }
    if (profile != NULL) {
        profile->setup += clock() - section_start;
    }

    write_ptr = output_buffer + output_capacity;
    for (position = length - 1; position >= 0; --position) {
        uint16_t start = stats[position].start;
        uint16_t frequency = stats[position].freq;
        clock_t renorm_start;
        clock_t encode_start;

        renorm_start = clock();
        while (state >= apex_rans_renorm_threshold((uint32_t)frequency)) {
            if (!apex_output_reserve(&output_buffer, &output_capacity, &write_ptr, 1u)) {
                PyMem_RawFree(output_buffer);
                PyMem_RawFree(stats);
                apex_model_free(&model);
                return NULL;
            }
            *--write_ptr = (uint8_t)(state & 0xffu);
            state >>= 8u;
        }
        if (profile != NULL) {
            profile->rans_renorm += clock() - renorm_start;
        }

        encode_start = clock();
        state = apex_rans_encode_symbol(state, start, frequency);
        if (profile != NULL) {
            profile->rans_encode += clock() - encode_start;
        }
    }

    section_start = clock();
    if (!apex_output_reserve(&output_buffer, &output_capacity, &write_ptr, 4u)) {
        PyMem_RawFree(output_buffer);
        PyMem_RawFree(stats);
        apex_model_free(&model);
        return NULL;
    }
    write_ptr -= 4u;
    write_ptr[0] = (uint8_t)(state & 0xffu);
    write_ptr[1] = (uint8_t)((state >> 8u) & 0xffu);
    write_ptr[2] = (uint8_t)((state >> 16u) & 0xffu);
    write_ptr[3] = (uint8_t)((state >> 24u) & 0xffu);

    payload_size = (size_t)((output_buffer + output_capacity) - write_ptr);
    result = PyBytes_FromStringAndSize(NULL, (Py_ssize_t)(8u + payload_size));
    if (result == NULL) {
        PyMem_RawFree(output_buffer);
        PyMem_RawFree(stats);
        apex_model_free(&model);
        return NULL;
    }

    result_bytes = PyBytes_AS_STRING(result);
    {
        uint64_t original_size = (uint64_t)length;
        result_bytes[0] = (char)(original_size & 0xffu);
        result_bytes[1] = (char)((original_size >> 8u) & 0xffu);
        result_bytes[2] = (char)((original_size >> 16u) & 0xffu);
        result_bytes[3] = (char)((original_size >> 24u) & 0xffu);
        result_bytes[4] = (char)((original_size >> 32u) & 0xffu);
        result_bytes[5] = (char)((original_size >> 40u) & 0xffu);
        result_bytes[6] = (char)((original_size >> 48u) & 0xffu);
        result_bytes[7] = (char)((original_size >> 56u) & 0xffu);
    }
    memcpy(result_bytes + 8, write_ptr, payload_size);
    if (profile != NULL) {
        profile->output_copy += clock() - section_start;
    }

    PyMem_RawFree(output_buffer);
    PyMem_RawFree(stats);
    apex_model_free(&model);
    if (profile != NULL) {
        profile->total = clock() - total_start;
    }
    return result;
}

static uint64_t
apex_read_u64_le(const uint8_t *bytes)
{
    return ((uint64_t)bytes[0]) |
           ((uint64_t)bytes[1] << 8u) |
           ((uint64_t)bytes[2] << 16u) |
           ((uint64_t)bytes[3] << 24u) |
           ((uint64_t)bytes[4] << 32u) |
           ((uint64_t)bytes[5] << 40u) |
           ((uint64_t)bytes[6] << 48u) |
           ((uint64_t)bytes[7] << 56u);
}

static uint32_t
apex_read_u32_le(const uint8_t *bytes)
{
    return ((uint32_t)bytes[0]) |
           ((uint32_t)bytes[1] << 8u) |
           ((uint32_t)bytes[2] << 16u) |
           ((uint32_t)bytes[3] << 24u);
}

static PyObject *
apex_decompress_bytes_impl(const uint8_t *data, Py_ssize_t length)
{
    uint64_t output_length_u64;
    Py_ssize_t output_length;
    const uint8_t *payload;
    Py_ssize_t payload_length;
    const uint8_t *read_ptr;
    const uint8_t *read_end;
    uint32_t state;
    PyObject *result = NULL;
    uint8_t *output;
    ApexPPMModel model;
    uint8_t history[APEX_MAX_ORDER];
    uint8_t history_len = 0u;
    Py_ssize_t position;

    if (length < 12) {
        PyErr_SetString(PyExc_ValueError, "compressed payload is too small");
        return NULL;
    }

    output_length_u64 = apex_read_u64_le(data);
    if (output_length_u64 > (uint64_t)PY_SSIZE_T_MAX) {
        PyErr_SetString(PyExc_OverflowError, "output size is too large");
        return NULL;
    }
    output_length = (Py_ssize_t)output_length_u64;

    payload = data + 8;
    payload_length = length - 8;
    if (payload_length < 4) {
        PyErr_SetString(PyExc_ValueError, "compressed payload is missing ANS state");
        return NULL;
    }

    state = apex_read_u32_le(payload);
    read_ptr = payload + 4;
    read_end = payload + payload_length;

    result = PyBytes_FromStringAndSize(NULL, output_length);
    if (result == NULL) {
        return NULL;
    }
    output = (uint8_t *)PyBytes_AS_STRING(result);

    if (!apex_model_init(&model)) {
        Py_DECREF(result);
        return NULL;
    }
    apex_init_reciprocals();

    for (position = 0; position < output_length; ++position) {
        uint16_t frequencies[256];
        uint16_t cumulative[257];
        uint32_t slot;
        uint32_t symbol;

        apex_ppm_build_frequencies(&model, history, history_len, frequencies, cumulative);

        slot = state & (APEX_ANS_TOTAL - 1u);
        for (symbol = 0u; symbol < 256u; ++symbol) {
            if (slot < cumulative[symbol + 1u]) {
                break;
            }
        }
        if (symbol == 256u || frequencies[symbol] == 0u) {
            apex_model_free(&model);
            Py_DECREF(result);
            PyErr_SetString(PyExc_ValueError, "invalid compressed stream");
            return NULL;
        }

        output[position] = (uint8_t)symbol;
        state = apex_rans_decode_symbol(state, cumulative[symbol], frequencies[symbol]);
        while (state < APEX_RANS_BYTE_L && read_ptr < read_end) {
            state = (state << 8u) | *read_ptr++;
        }

        apex_ppm_update(&model, history, history_len, (uint8_t)symbol);
        if (PyErr_Occurred()) {
            apex_model_free(&model);
            Py_DECREF(result);
            return NULL;
        }
        apex_history_push(history, &history_len, (uint8_t)symbol);
    }

    apex_model_free(&model);
    return result;
}

static PyObject *
py_hashmap_self_test(PyObject *self, PyObject *args)
{
    Py_ssize_t count = 10000;
    Py_ssize_t i;
    ApexHashMap map;
    PyObject *result;
    PyObject *elapsed_obj;
    uint32_t found = 0u;
    uint32_t missing = 0u;
    uint32_t max_value = 0u;
    clock_t start_time;
    clock_t end_time;
    double elapsed_seconds;

    (void)self;

    if (!PyArg_ParseTuple(args, "|n", &count)) {
        return NULL;
    }
    if (count < 1 || (uint64_t)count > APEX_HASHMAP_MAX_LOAD) {
        PyErr_Format(
            PyExc_ValueError,
            "count must be between 1 and %u",
            (unsigned int)APEX_HASHMAP_MAX_LOAD
        );
        return NULL;
    }

    if (!apex_hashmap_init(&map)) {
        return NULL;
    }

    start_time = clock();
    for (i = 0; i < count; ++i) {
        uint64_t key = apex_mix64((uint64_t)i + UINT64_C(0x9e3779b97f4a7c15));
        uint32_t index = (uint32_t)(key & (APEX_HASHMAP_CAPACITY - 1u));
        while (map.slots[index].fingerprint != APEX_HASHMAP_EMPTY &&
               map.slots[index].fingerprint != key) {
            index = (index + 1u) & (APEX_HASHMAP_CAPACITY - 1u);
        }
        if (map.slots[index].fingerprint == APEX_HASHMAP_EMPTY) {
            map.slots[index].fingerprint = key;
            map.slots[index].context_index = (uint32_t)i;
            map.used += 1u;
        }
    }

    for (i = 0; i < count; ++i) {
        uint64_t key = apex_mix64((uint64_t)i + UINT64_C(0x9e3779b97f4a7c15));
        uint32_t index = (uint32_t)(key & (APEX_HASHMAP_CAPACITY - 1u));
        while (map.slots[index].fingerprint != APEX_HASHMAP_EMPTY) {
            if (map.slots[index].fingerprint == key) {
                found += 1u;
                if (map.slots[index].context_index > max_value) {
                    max_value = map.slots[index].context_index;
                }
                break;
            }
            index = (index + 1u) & (APEX_HASHMAP_CAPACITY - 1u);
        }
        if (map.slots[index].fingerprint == APEX_HASHMAP_EMPTY) {
            missing += 1u;
        }
    }
    end_time = clock();

    elapsed_seconds = (double)(end_time - start_time) / (double)CLOCKS_PER_SEC;
    elapsed_obj = PyFloat_FromDouble(elapsed_seconds);
    if (elapsed_obj == NULL) {
        apex_hashmap_free(&map);
        return NULL;
    }

    result = Py_BuildValue(
        "{s:n,s:I,s:I,s:I,s:O,s:K,s:I}",
        "count",
        count,
        "used",
        map.used,
        "found",
        found,
        "missing",
        missing,
        "elapsed_seconds",
        elapsed_obj,
        "memory_bytes",
        (unsigned long long)(sizeof(ApexHashSlot) * APEX_HASHMAP_CAPACITY),
        "max_value_seen",
        max_value
    );
    Py_DECREF(elapsed_obj);
    apex_hashmap_free(&map);
    return result;
}

static PyObject *
py_ppm_benchmark(PyObject *self, PyObject *args)
{
    Py_buffer data_view;
    ApexPPMModel model;
    const uint8_t *data;
    Py_ssize_t length;
    Py_ssize_t position;
    uint8_t history[APEX_MAX_ORDER];
    uint8_t history_len = 0u;
    double correct_probability_sum = 0.0;
    clock_t start_time;
    clock_t end_time;
    double elapsed_seconds;
    PyObject *result;
    PyObject *avg_prob_obj;
    PyObject *elapsed_obj;
    PyObject *throughput_obj;

    (void)self;

    if (!PyArg_ParseTuple(args, "y*", &data_view)) {
        return NULL;
    }

    data = (const uint8_t *)data_view.buf;
    length = data_view.len;

    if (!apex_model_init(&model)) {
        PyBuffer_Release(&data_view);
        return NULL;
    }

    start_time = clock();
    for (position = 0; position < length; ++position) {
        double probabilities[256];
        uint8_t symbol = data[position];

        apex_ppm_predict(&model, history, history_len, probabilities);
        correct_probability_sum += probabilities[symbol];
        apex_ppm_update(&model, history, history_len, symbol);
        if (PyErr_Occurred()) {
            apex_model_free(&model);
            PyBuffer_Release(&data_view);
            return NULL;
        }
        apex_history_push(history, &history_len, symbol);
    }
    end_time = clock();

    elapsed_seconds = (double)(end_time - start_time) / (double)CLOCKS_PER_SEC;
    if (elapsed_seconds <= 0.0) {
        elapsed_seconds = 1e-9;
    }

    avg_prob_obj = PyFloat_FromDouble(correct_probability_sum / (double)length);
    elapsed_obj = PyFloat_FromDouble(elapsed_seconds);
    throughput_obj = PyFloat_FromDouble(((double)length / (1024.0 * 1024.0)) / elapsed_seconds);
    if (avg_prob_obj == NULL || elapsed_obj == NULL || throughput_obj == NULL) {
        Py_XDECREF(avg_prob_obj);
        Py_XDECREF(elapsed_obj);
        Py_XDECREF(throughput_obj);
        apex_model_free(&model);
        PyBuffer_Release(&data_view);
        return NULL;
    }

    result = Py_BuildValue(
        "{s:O,s:O,s:O,s:n,s:I,s:K}",
        "average_correct_probability",
        avg_prob_obj,
        "elapsed_seconds",
        elapsed_obj,
        "throughput_mib_per_s",
        throughput_obj,
        "input_bytes",
        length,
        "contexts_used",
        model.context_count,
        "memory_pool_bytes",
        (unsigned long long)model.pool_bytes
    );
    Py_DECREF(avg_prob_obj);
    Py_DECREF(elapsed_obj);
    Py_DECREF(throughput_obj);
    apex_model_free(&model);
    PyBuffer_Release(&data_view);
    return result;
}

static PyObject *
py_compress(PyObject *self, PyObject *args)
{
    Py_buffer data_view;
    PyObject *result;

    (void)self;

    if (!PyArg_ParseTuple(args, "y*", &data_view)) {
        return NULL;
    }

    result = apex_compress_bytes_impl((const uint8_t *)data_view.buf, data_view.len, NULL);
    PyBuffer_Release(&data_view);
    return result;
}

static double
apex_clock_to_seconds(clock_t ticks)
{
    return (double)ticks / (double)CLOCKS_PER_SEC;
}

static PyObject *
py_compress_profile(PyObject *self, PyObject *args)
{
    Py_buffer data_view;
    ApexCompressProfile profile;
    PyObject *compressed = NULL;
    PyObject *result = NULL;
    Py_ssize_t compressed_size;
    double total_seconds;
    double predict_seconds;
    double update_seconds;
    double quantize_seconds;
    double rans_encode_seconds;
    double rans_renorm_seconds;
    double setup_seconds;
    double output_copy_seconds;
    double other_seconds;

    (void)self;

    if (!PyArg_ParseTuple(args, "y*", &data_view)) {
        return NULL;
    }

    compressed = apex_compress_bytes_impl((const uint8_t *)data_view.buf, data_view.len, &profile);
    PyBuffer_Release(&data_view);
    if (compressed == NULL) {
        return NULL;
    }

    compressed_size = PyBytes_GET_SIZE(compressed);
    total_seconds = apex_clock_to_seconds(profile.total);
    predict_seconds = apex_clock_to_seconds(profile.predict);
    update_seconds = apex_clock_to_seconds(profile.update);
    quantize_seconds = apex_clock_to_seconds(profile.quantize);
    rans_encode_seconds = apex_clock_to_seconds(profile.rans_encode);
    rans_renorm_seconds = apex_clock_to_seconds(profile.rans_renorm);
    setup_seconds = apex_clock_to_seconds(profile.setup);
    output_copy_seconds = apex_clock_to_seconds(profile.output_copy);
    other_seconds = total_seconds - (
        predict_seconds +
        update_seconds +
        quantize_seconds +
        rans_encode_seconds +
        rans_renorm_seconds +
        setup_seconds +
        output_copy_seconds
    );
    if (other_seconds < 0.0) {
        other_seconds = 0.0;
    }

    result = Py_BuildValue(
        "{s:n,s:d,s:d,s:d,s:d,s:d,s:d,s:d,s:d,s:d}",
        "compressed_size",
        compressed_size,
        "total_seconds",
        total_seconds,
        "ppm_predict_seconds",
        predict_seconds,
        "ppm_update_seconds",
        update_seconds,
        "quantize_seconds",
        quantize_seconds,
        "rans_encode_seconds",
        rans_encode_seconds,
        "rans_renorm_seconds",
        rans_renorm_seconds,
        "setup_seconds",
        setup_seconds,
        "output_copy_seconds",
        output_copy_seconds,
        "other_seconds",
        other_seconds
    );
    Py_DECREF(compressed);
    return result;
}

static PyObject *
py_direct_stat_profile(PyObject *self, PyObject *args)
{
    Py_buffer data_view;
    ApexPPMModel model;
    ApexDirectStatProfile profile;
    const uint8_t *data;
    Py_ssize_t length;
    Py_ssize_t position;
    uint8_t history[APEX_MAX_ORDER];
    uint8_t history_len = 0u;
    PyObject *result;

    (void)self;

    if (!PyArg_ParseTuple(args, "y*", &data_view)) {
        return NULL;
    }

    data = (const uint8_t *)data_view.buf;
    length = data_view.len;
    memset(&profile, 0, sizeof(profile));
    apex_init_reciprocals();

    if (!apex_model_init(&model)) {
        PyBuffer_Release(&data_view);
        return NULL;
    }

    for (position = 0; position < length; ++position) {
        uint16_t start;
        uint16_t freq;
        uint8_t symbol = data[position];

        apex_ppm_symbol_stat(&model, history, history_len, symbol, &start, &freq, &profile);
        apex_ppm_update(&model, history, history_len, symbol);
        if (PyErr_Occurred()) {
            apex_model_free(&model);
            PyBuffer_Release(&data_view);
            return NULL;
        }
        apex_history_push(history, &history_len, symbol);
    }

    result = Py_BuildValue(
        "{s:d,s:d,s:d,s:K}",
        "avg_sparse_entries_per_lookup",
        profile.lookups ? (double)profile.backoff_entry_visits / (double)profile.lookups : 0.0,
        "avg_backoff_levels_before_symbol",
        profile.lookups ? (double)profile.levels_before_symbol / (double)profile.lookups : 0.0,
        "avg_postprocess_symbol_revisits",
        profile.lookups ? (double)profile.postprocess_symbol_visits / (double)profile.lookups : 0.0,
        "lookups",
        (unsigned long long)profile.lookups
    );

    apex_model_free(&model);
    PyBuffer_Release(&data_view);
    return result;
}

static PyObject *
py_self_check(PyObject *self, PyObject *args)
{
    Py_buffer data_view;
    ApexPPMModel model;
    const uint8_t *data;
    Py_ssize_t length;
    Py_ssize_t position;
    uint8_t history[APEX_MAX_ORDER];
    uint8_t history_len = 0u;

    (void)self;

    if (!PyArg_ParseTuple(args, "y*", &data_view)) {
        return NULL;
    }

    data = (const uint8_t *)data_view.buf;
    length = data_view.len;
    apex_init_reciprocals();

    if (!apex_model_init(&model)) {
        PyBuffer_Release(&data_view);
        return NULL;
    }

    for (position = 0; position < length; ++position) {
        uint8_t symbol = data[position];
        uint16_t start;
        uint16_t freq;
        uint16_t frequencies[256];
        uint16_t cumulative[257];

        apex_ppm_symbol_stat(&model, history, history_len, symbol, &start, &freq, NULL);
        apex_ppm_build_frequencies(&model, history, history_len, frequencies, cumulative);

        if (start != cumulative[symbol] || freq != frequencies[symbol]) {
            PyObject *result = Py_BuildValue(
                "{s:n,s:I,s:I,s:I,s:I,s:I}",
                "position", position,
                "symbol", (unsigned int)symbol,
                "start_direct", (unsigned int)start,
                "start_full", (unsigned int)cumulative[symbol],
                "freq_direct", (unsigned int)freq,
                "freq_full", (unsigned int)frequencies[symbol]
            );
            apex_model_free(&model);
            PyBuffer_Release(&data_view);
            return result;
        }

        apex_ppm_update(&model, history, history_len, symbol);
        if (PyErr_Occurred()) {
            apex_model_free(&model);
            PyBuffer_Release(&data_view);
            return NULL;
        }
        apex_history_push(history, &history_len, symbol);
    }

    apex_model_free(&model);
    PyBuffer_Release(&data_view);
    return Py_BuildValue("{s:s}", "status", "ok");
}

static PyObject *
py_decompress(PyObject *self, PyObject *args)
{
    Py_buffer data_view;
    PyObject *result;

    (void)self;

    if (!PyArg_ParseTuple(args, "y*", &data_view)) {
        return NULL;
    }

    result = apex_decompress_bytes_impl((const uint8_t *)data_view.buf, data_view.len);
    PyBuffer_Release(&data_view);
    return result;
}

static PyMethodDef apex_methods[] = {
    {"hashmap_self_test", py_hashmap_self_test, METH_VARARGS, "Run the Stage 1 hash map self-test."},
    {"ppm_benchmark", py_ppm_benchmark, METH_VARARGS, "Run native PPM predict+update across a byte stream."},
    {"compress", py_compress, METH_VARARGS, "Compress a byte string with native PPM + rANS."},
    {"compress_profile", py_compress_profile, METH_VARARGS, "Profile native compression by major hot-path section."},
    {"direct_stat_profile", py_direct_stat_profile, METH_VARARGS, "Measure inner-loop behavior of direct-symbol stat construction."},
    {"self_check", py_self_check, METH_VARARGS, "Compare direct symbol stats against the full decoder table."},
    {"decompress", py_decompress, METH_VARARGS, "Decompress a byte string produced by apex_core.compress()."},
    {NULL, NULL, 0, NULL}
};

static struct PyModuleDef apex_module = {
    PyModuleDef_HEAD_INIT,
    "apex_core",
    "Stage 3 APEX native core",
    -1,
    apex_methods
};

PyMODINIT_FUNC
PyInit_apex_core(void)
{
    return PyModule_Create(&apex_module);
}
