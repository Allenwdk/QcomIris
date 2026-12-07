#pragma once
/*
 * iris_out_fifo.h - Circular output frame FIFO ring (capacity 32) for QcomIris.sys.
 * Pure header shared by kmd/QcomIris.c (protected by KSPIN_LOCK) and host ASan+UBSan tests.
 */
#include <stdint.h>
#include <stdbool.h>
#include "QcomIrisSession.h"

#define IRIS_OUT_FIFO_CAP   32U
#define IRIS_OUT_FIFO_MASK  (IRIS_OUT_FIFO_CAP - 1U)

typedef struct _IRIS_OUT_FIFO {
    struct qcom_iris_frame items[IRIS_OUT_FIFO_CAP];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint32_t dropped;
} IRIS_OUT_FIFO;

static inline void iris_out_fifo_init(IRIS_OUT_FIFO *q) {
    q->head = 0U;
    q->tail = 0U;
    q->count = 0U;
    q->dropped = 0U;
}

static inline bool iris_out_fifo_empty(const IRIS_OUT_FIFO *q) {
    return q->count == 0U;
}

static inline bool iris_out_fifo_full(const IRIS_OUT_FIFO *q) {
    return q->count >= IRIS_OUT_FIFO_CAP;
}

static inline uint32_t iris_out_fifo_count(const IRIS_OUT_FIFO *q) {
    return q->count;
}

static inline bool iris_out_fifo_push(IRIS_OUT_FIFO *q, const struct qcom_iris_frame *f) {
    if (!q || !f || q->count >= IRIS_OUT_FIFO_CAP) {
        if (q) q->dropped++;
        return false;
    }
    q->items[q->tail] = *f;
    q->tail = (q->tail + 1U) & IRIS_OUT_FIFO_MASK;
    q->count++;
    return true;
}

static inline bool iris_out_fifo_peek(const IRIS_OUT_FIFO *q, struct qcom_iris_frame *out) {
    if (!q || q->count == 0U) return false;
    if (out) *out = q->items[q->head];
    return true;
}

static inline bool iris_out_fifo_pop(IRIS_OUT_FIFO *q, struct qcom_iris_frame *out) {
    if (!q || q->count == 0U) return false;
    if (out) *out = q->items[q->head];
    q->head = (q->head + 1U) & IRIS_OUT_FIFO_MASK;
    q->count--;
    return true;
}
