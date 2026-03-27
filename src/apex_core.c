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
#define APEX_HASHMAP_EMPTY UINT64_C(0xFFFFFFFFFFFFFFFF)
#define APEX_CONTEXT_TOTAL_LIMIT 4096u

#define APEX_ANS_SCALE_BITS 15u
#define APEX_ANS_TOTAL (1u << APEX_ANS_SCALE_BITS)
#define APEX_RANS_BYTE_L (1u << 23)

#pragma pack(push, 1)
typedef struct {
    uint64_t fingerprint;
    uint32_t context_index;
} ApexHashSlot;

typedef struct {
    uint64_t fingerprint;
    uint8_t order;
    uint8_t bytes[APEX_MAX_ORDER];
    uint16_t total;
    uint8_t counts[256];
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
    memset(model->contexts[context_index].counts, 0, sizeof(model->contexts[context_index].counts));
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
    uint32_t total = 0u;

    for (i = 0; i < 256u; ++i) {
        uint8_t count = context->counts[i];
        if (count > 1u) {
            count = (uint8_t)((count + 1u) >> 1);
            context->counts[i] = count;
        }
        total += context->counts[i];
    }
    context->total = (uint16_t)total;
}

static void
apex_context_increment(ApexContext *context, uint8_t symbol)
{
    if (context->total >= APEX_CONTEXT_TOTAL_LIMIT || context->counts[symbol] == 255u) {
        apex_context_rescale(context);
    }

    if (context->counts[symbol] < 255u) {
        context->counts[symbol] += 1u;
        context->total += 1u;
    }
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

        apex_extract_context_bytes(history, history_len, (uint8_t)order, context_bytes);
        context = apex_model_get_context(model, (uint8_t)order, context_bytes);
        if (context == NULL || context->total == 0u) {
            continue;
        }

        for (i = 0; i < 256u; ++i) {
            if (!excluded[i] && context->counts[i] > 0u) {
                visible_total += context->counts[i];
                unique_visible += 1u;
            }
        }

        if (visible_total == 0u) {
            continue;
        }

        {
            double denominator = (double)(visible_total + unique_visible);
            double symbol_mass_scale = remaining / denominator;
            double escape_mass = remaining * ((double)unique_visible / denominator);

            for (i = 0; i < 256u; ++i) {
                uint8_t count = context->counts[i];
                if (!excluded[i] && count > 0u) {
                    probabilities[i] += symbol_mass_scale * (double)count;
                    excluded[i] = 1u;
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
    ApexPPMModel *model
)
{
    uint8_t history[APEX_MAX_ORDER];
    uint8_t history_len = 0u;
    Py_ssize_t position;

    for (position = 0; position < length; ++position) {
        double probabilities[256];
        uint16_t frequencies[256];
        uint16_t cumulative[257];
        uint8_t symbol = data[position];

        apex_ppm_predict(model, history, history_len, probabilities);
        apex_quantize_probabilities(probabilities, frequencies, cumulative);
        stats[position].start = cumulative[symbol];
        stats[position].freq = frequencies[symbol];

        apex_ppm_update(model, history, history_len, symbol);
        if (PyErr_Occurred()) {
            return 0;
        }
        apex_history_push(history, &history_len, symbol);
    }

    return 1;
}

static PyObject *
apex_compress_bytes_impl(const uint8_t *data, Py_ssize_t length)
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

    if (!apex_model_init(&model)) {
        return NULL;
    }

    stats = (ApexSymbolStat *)PyMem_RawMalloc(sizeof(ApexSymbolStat) * (size_t)(length > 0 ? length : 1));
    if (stats == NULL) {
        apex_model_free(&model);
        PyErr_NoMemory();
        return NULL;
    }

    if (!apex_build_symbol_stats(data, length, stats, &model)) {
        PyMem_RawFree(stats);
        apex_model_free(&model);
        return NULL;
    }

    output_capacity = (size_t)(length > 0 ? length : 1) + 65536u;
    output_buffer = (uint8_t *)PyMem_RawMalloc(output_capacity);
    if (output_buffer == NULL) {
        PyMem_RawFree(stats);
        apex_model_free(&model);
        PyErr_NoMemory();
        return NULL;
    }

    write_ptr = output_buffer + output_capacity;
    for (position = length - 1; position >= 0; --position) {
        uint16_t start = stats[position].start;
        uint16_t frequency = stats[position].freq;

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
        state = apex_rans_encode_symbol(state, start, frequency);
    }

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

    PyMem_RawFree(output_buffer);
    PyMem_RawFree(stats);
    apex_model_free(&model);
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

    for (position = 0; position < output_length; ++position) {
        double probabilities[256];
        uint16_t frequencies[256];
        uint16_t cumulative[257];
        uint32_t slot;
        uint32_t symbol;

        apex_ppm_predict(&model, history, history_len, probabilities);
        apex_quantize_probabilities(probabilities, frequencies, cumulative);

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

    result = apex_compress_bytes_impl((const uint8_t *)data_view.buf, data_view.len);
    PyBuffer_Release(&data_view);
    return result;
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
