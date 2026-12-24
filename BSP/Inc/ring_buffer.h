/**
 * @file    ring_buffer.h
 * @brief   轻量字节环形缓冲区（SPSC，无锁，2 的幂容量）
 * @details 设计参考 Linux kfifo 与常见嵌入式 ring buffer 实现：
 *          - 只需要 head / tail 两个单调递增的 16 位索引，不再维护 Count，
 *            避免“索引与计数不同步”这类经典 bug；
 *          - 容量必须是 2 的幂，索引通过 mask 取模，读写路径无除法/取余；
 *          - 数据区写入完成并发布 tail 后生产者才可见（__DMB / 编译器屏障）；
 *          - 单生产者单消费者（中断写主循环读，或主循环写中断读），
 *            共享索引只在各自一方修改，不需要关中断；
 *          - 批量 read/write 允许跨回卷点，最多两段 memcpy。
 *
 *          如果存在多个生产者或多个消费者，请在调用方用临界区串行化。
 *
 *          不要用 uint16_t 的 used = tail - head 去比较大小，直接使用
 *          ring_buffer_used()/free() 即可；容量上限为 32768 字节。
 *
 * @author  西伯利亚小菜狗
 */

#ifndef RING_BUFFER_H
#define RING_BUFFER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 环形缓冲区控制块
 * @note  buffer 指向调用方提供的静态存储区，控制块本身不包含数据区，
 *        便于在句柄里内嵌固定大小缓冲区，也便于主机端单元测试。
 */
typedef struct {
    uint8_t *buffer;           /**< 数据存储区 */
    uint16_t capacity;         /**< 容量，必须为 2 的幂 */
    uint16_t mask;             /**< capacity - 1 */
    volatile uint16_t head;    /**< 消费者读索引（只由消费者写） */
    volatile uint16_t tail;    /**< 生产者写索引（只由生产者写） */
} ring_buffer_t;

/**
 * @brief 初始化环形缓冲区
 * @param rb       控制块
 * @param storage  数据存储区（调用方保证生命周期）
 * @param capacity 容量，必须是 2 的幂且 ≤ 32768
 * @return true 初始化成功；false 参数非法
 */
bool ring_buffer_init(ring_buffer_t *rb, uint8_t *storage, uint16_t capacity);

/** @brief 清空缓冲区（仅在没有并发访问时调用） */
void ring_buffer_reset(ring_buffer_t *rb);

/** @brief 当前已用字节数（S 到 C 的“近似一致”快照，SPSC 下可用） */
uint16_t ring_buffer_used(const ring_buffer_t *rb);

/** @brief 当前剩余可写字节数 */
uint16_t ring_buffer_free(const ring_buffer_t *rb);

/** @brief 是否为空 */
bool ring_buffer_is_empty(const ring_buffer_t *rb);

/** @brief 是否已满 */
bool ring_buffer_is_full(const ring_buffer_t *rb);

/**
 * @brief 批量写入（生产者调用）
 * @param rb   控制块
 * @param data 源数据
 * @param len  期望写入长度
 * @return 实际写入长度（缓冲区满时只写能放下的部分，剩余丢弃由调用方统计）
 */
uint16_t ring_buffer_write(ring_buffer_t *rb, const uint8_t *data, uint16_t len);

/**
 * @brief 批量读取（消费者调用）
 * @param rb   控制块
 * @param data 目标数据
 * @param len  期望读取长度
 * @return 实际读取长度（缓冲区空时只返回已有部分）
 */
uint16_t ring_buffer_read(ring_buffer_t *rb, uint8_t *data, uint16_t len);

/**
 * @brief 批量窥视（消费数据但不移动 head）
 * @param rb   控制块
 * @param data 目标数据
 * @param len  期望读取长度
 * @return 实际拷贝长度
 */
uint16_t ring_buffer_peek(const ring_buffer_t *rb, uint8_t *data, uint16_t len);

/**
 * @brief 丢弃最旧的 len 个字节（不读取数据）
 * @return 实际丢弃长度
 */
uint16_t ring_buffer_skip(ring_buffer_t *rb, uint16_t len);

/** @brief 写入单字节，失败（满）返回 false */
bool ring_buffer_put(ring_buffer_t *rb, uint8_t value);

/** @brief 读取单字节，空返回 false（此时 *value 不变） */
bool ring_buffer_get(ring_buffer_t *rb, uint8_t *value);

#ifdef __cplusplus
}
#endif

#endif /* RING_BUFFER_H */
