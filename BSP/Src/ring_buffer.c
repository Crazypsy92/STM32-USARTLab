/**
 * @file    ring_buffer.c
 * @brief   轻量字节环形缓冲区实现（SPSC，无锁，2 的幂容量）
 * @author  西伯利亚小菜狗
 */

#include "ring_buffer.h"

#include <string.h>

/* 发布索引前需要保证数据区读写已经完成：
 * - Cortex-M3：__DMB()（等价于 DMB SY），阻止 CPU 与编译器乱序；
 * - 主机端单元测试：退化为编译器屏障。 */
#if defined(__arm__) || defined(__thumb__) || defined(__ARM_ARCH)
#define RB_BARRIER()  __asm__ volatile ("dmb sy" ::: "memory")
#else
#define RB_BARRIER()  __asm__ volatile ("" ::: "memory")
#endif

#define RB_MAX_CAPACITY (0x8000U)

/* 读取一次一致的 head/tail 快照并返回已用字节数。
 * 在 SPSC 模型下，生产者只改 tail、消费者只改 head，
 * 两个 16 位对齐访问在 Cortex-M3 上是原子的；即使两次读取之间
 * 对方更新了索引，无符号差值最多只会让结果偏大/偏小一帧，
 * 不会产生索引错位。 */
static inline uint16_t rb_used_snapshot(const ring_buffer_t *rb)
{
    uint16_t tail = rb->tail;
    uint16_t head = rb->head;
    return (uint16_t)(tail - head);
}

bool ring_buffer_init(ring_buffer_t *rb, uint8_t *storage, uint16_t capacity)
{
    if (rb == NULL || storage == NULL) {
        return false;
    }
    if (capacity < 2U || (capacity & (uint16_t)(capacity - 1U)) != 0U) {
        return false;
    }
    if (capacity > RB_MAX_CAPACITY) {
        return false;
    }

    rb->buffer   = storage;
    rb->capacity = capacity;
    rb->mask     = (uint16_t)(capacity - 1U);
    rb->head     = 0U;
    rb->tail     = 0U;
    return true;
}

void ring_buffer_reset(ring_buffer_t *rb)
{
    if (rb == NULL) {
        return;
    }
    rb->head = 0U;
    rb->tail = 0U;
}

uint16_t ring_buffer_used(const ring_buffer_t *rb)
{
    if (rb == NULL) {
        return 0U;
    }
    return rb_used_snapshot(rb);
}

uint16_t ring_buffer_free(const ring_buffer_t *rb)
{
    uint16_t used;

    if (rb == NULL) {
        return 0U;
    }
    used = rb_used_snapshot(rb);
    return (used >= rb->capacity) ? 0U : (uint16_t)(rb->capacity - used);
}

bool ring_buffer_is_empty(const ring_buffer_t *rb)
{
    return (ring_buffer_used(rb) == 0U);
}

bool ring_buffer_is_full(const ring_buffer_t *rb)
{
    return (ring_buffer_used(rb) >= rb->capacity);
}

uint16_t ring_buffer_write(ring_buffer_t *rb, const uint8_t *data, uint16_t len)
{
    uint16_t head;
    uint16_t tail;
    uint16_t free_bytes;
    uint16_t offset;
    uint16_t first;

    if (rb == NULL || data == NULL || len == 0U) {
        return 0U;
    }

    head = rb->head;
    tail = rb->tail;
    free_bytes = (uint16_t)(rb->capacity - (uint16_t)(tail - head));
    if (len > free_bytes) {
        len = free_bytes;
    }
    if (len == 0U) {
        return 0U;
    }

    offset = (uint16_t)(tail & rb->mask);
    first  = (uint16_t)(rb->capacity - offset);
    if (first > len) {
        first = len;
    }

    memcpy(&rb->buffer[offset], data, first);
    if (len > first) {
        memcpy(&rb->buffer[0], &data[first], (size_t)(len - first));
    }

    /* 数据区写完后再发布新的 tail，消费者看到 tail 时数据一定可见 */
    RB_BARRIER();
    rb->tail = (uint16_t)(tail + len);
    return len;
}

uint16_t ring_buffer_read(ring_buffer_t *rb, uint8_t *data, uint16_t len)
{
    uint16_t head;
    uint16_t tail;
    uint16_t used;
    uint16_t offset;
    uint16_t first;

    if (rb == NULL || data == NULL || len == 0U) {
        return 0U;
    }

    head = rb->head;
    tail = rb->tail;
    used = (uint16_t)(tail - head);
    if (len > used) {
        len = used;
    }
    if (len == 0U) {
        return 0U;
    }

    offset = (uint16_t)(head & rb->mask);
    first  = (uint16_t)(rb->capacity - offset);
    if (first > len) {
        first = len;
    }

    RB_BARRIER();
    memcpy(&data[0], &rb->buffer[offset], first);
    if (len > first) {
        memcpy(&data[first], &rb->buffer[0], (size_t)(len - first));
    }

    /* 数据读完后再释放空间，生产者看到新 head 才会复用这一段 */
    RB_BARRIER();
    rb->head = (uint16_t)(head + len);
    return len;
}

uint16_t ring_buffer_peek(const ring_buffer_t *rb, uint8_t *data, uint16_t len)
{
    uint16_t head;
    uint16_t tail;
    uint16_t used;
    uint16_t offset;
    uint16_t first;

    if (rb == NULL || data == NULL || len == 0U) {
        return 0U;
    }

    head = rb->head;
    tail = rb->tail;
    used = (uint16_t)(tail - head);
    if (len > used) {
        len = used;
    }
    if (len == 0U) {
        return 0U;
    }

    RB_BARRIER();
    offset = (uint16_t)(head & rb->mask);
    first  = (uint16_t)(rb->capacity - offset);
    if (first > len) {
        first = len;
    }
    memcpy(&data[0], &rb->buffer[offset], first);
    if (len > first) {
        memcpy(&data[first], &rb->buffer[0], (size_t)(len - first));
    }
    return len;
}

uint16_t ring_buffer_skip(ring_buffer_t *rb, uint16_t len)
{
    uint16_t head;
    uint16_t tail;
    uint16_t used;

    if (rb == NULL || len == 0U) {
        return 0U;
    }
    head = rb->head;
    tail = rb->tail;
    used = (uint16_t)(tail - head);
    if (len > used) {
        len = used;
    }
    if (len == 0U) {
        return 0U;
    }
    RB_BARRIER();
    rb->head = (uint16_t)(head + len);
    return len;
}

bool ring_buffer_put(ring_buffer_t *rb, uint8_t value)
{
    uint16_t head;
    uint16_t tail;

    if (rb == NULL) {
        return false;
    }
    head = rb->head;
    tail = rb->tail;
    if ((uint16_t)(tail - head) >= rb->capacity) {
        return false;
    }
    rb->buffer[tail & rb->mask] = value;
    RB_BARRIER();
    rb->tail = (uint16_t)(tail + 1U);
    return true;
}

bool ring_buffer_get(ring_buffer_t *rb, uint8_t *value)
{
    uint16_t head;
    uint16_t tail;

    if (rb == NULL || value == NULL) {
        return false;
    }
    head = rb->head;
    tail = rb->tail;
    if (tail == head) {
        return false;
    }
    RB_BARRIER();
    *value = rb->buffer[head & rb->mask];
    RB_BARRIER();
    rb->head = (uint16_t)(head + 1U);
    return true;
}
