/**
 * @file    ring_buffer_test.c
 * @brief   ring_buffer 主机端单元测试（gcc 直接编译运行）
 * @note    不依赖 STM32 头文件；用于验证容量校验、批量读写、回卷、
 *          满/空边界以及长时间随机读写与参考模型的逐字节一致性。
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../BSP/Inc/ring_buffer.h"

static uint32_t s_rng = 0x12345678U;

static uint32_t rnd32(void)
{
    s_rng = s_rng * 1664525U + 1013904223U;
    return s_rng;
}

static void test_init(void)
{
    ring_buffer_t rb;
    uint8_t mem[64];

    assert(ring_buffer_init(NULL, mem, 64) == false);
    assert(ring_buffer_init(&rb, NULL, 64) == false);
    assert(ring_buffer_init(&rb, mem, 0) == false);
    assert(ring_buffer_init(&rb, mem, 1) == false);
    assert(ring_buffer_init(&rb, mem, 30) == false);
    assert(ring_buffer_init(&rb, mem, 65535) == false);
    assert(ring_buffer_init(&rb, mem, 64) == true);
    assert(ring_buffer_is_empty(&rb));
    assert(ring_buffer_used(&rb) == 0);
    assert(ring_buffer_free(&rb) == 64);
}

static void test_put_get_and_full(void)
{
    ring_buffer_t rb;
    uint8_t mem[8];
    uint8_t v;

    assert(ring_buffer_init(&rb, mem, 8));
    for (uint8_t i = 0; i < 8; i++) {
        assert(ring_buffer_put(&rb, (uint8_t)(0xA0U + i)));
    }
    assert(ring_buffer_is_full(&rb));
    assert(ring_buffer_used(&rb) == 8);
    assert(ring_buffer_put(&rb, 0xEEU) == false);

    for (uint8_t i = 0; i < 8; i++) {
        assert(ring_buffer_get(&rb, &v));
        assert(v == (uint8_t)(0xA0U + i));
    }
    assert(ring_buffer_is_empty(&rb));
    assert(ring_buffer_get(&rb, &v) == false);
}

static void test_bulk_and_wrap(void)
{
    ring_buffer_t rb;
    uint8_t mem[32];
    uint8_t src[64];
    uint8_t dst[64];

    assert(ring_buffer_init(&rb, mem, 32));
    for (uint16_t i = 0; i < sizeof(src); i++) {
        src[i] = (uint8_t)(i * 7U + 3U);
    }

    /* 先写满并验证超出部分被拒绝 */
    assert(ring_buffer_write(&rb, src, 32) == 32);
    assert(ring_buffer_free(&rb) == 0);
    assert(ring_buffer_write(&rb, src, 8) == 0);

    /* 读 20 字节（head 前进到 20），再写 20 字节跨越回卷点 */
    assert(ring_buffer_read(&rb, dst, 20) == 20);
    assert(memcmp(dst, src, 20) == 0);
    assert(ring_buffer_free(&rb) == 20);
    assert(ring_buffer_write(&rb, &src[32], 20) == 20);
    assert(ring_buffer_is_full(&rb));

    /* 剩余数据应当是 src[20..31] + src[32..51] */
    assert(ring_buffer_peek(&rb, dst, 32) == 32);
    assert(memcmp(dst, &src[20], 32) == 0);
    assert(ring_buffer_used(&rb) == 32); /* peek 不消费 */

    assert(ring_buffer_skip(&rb, 4) == 4);
    assert(ring_buffer_read(&rb, dst, 32) == 28);
    assert(memcmp(dst, &src[24], 28) == 0);
    assert(ring_buffer_is_empty(&rb));

    ring_buffer_reset(&rb);
    assert(ring_buffer_is_empty(&rb));
    assert(ring_buffer_free(&rb) == 32);
}

/* 单字节/小批量随机读写，与参考队列逐字节比对，覆盖大量回卷 */
static void test_random_against_model(void)
{
    ring_buffer_t rb;
    uint8_t mem[64];
    uint8_t model[64];
    uint16_t m_head = 0, m_tail = 0;
    uint8_t tmp[64];

    assert(ring_buffer_init(&rb, mem, 64));

    for (uint32_t iter = 0; iter < 200000U; iter++) {
        uint32_t op = rnd32() % 3U;

        if (op == 0U) {
            /* 随机长度写入：期望写入量 = min(len, free) */
            uint16_t len = (uint16_t)(rnd32() % 40U);
            uint8_t  buf[40];
            for (uint16_t i = 0; i < len; i++) {
                buf[i] = (uint8_t)rnd32();
            }
            uint16_t free_bytes = (uint16_t)(64U - (uint16_t)(m_tail - m_head));
            uint16_t expect = (len < free_bytes) ? len : free_bytes;
            uint16_t got = ring_buffer_write(&rb, buf, len);
            assert(got == expect);
            for (uint16_t i = 0; i < got; i++) {
                model[m_tail & 63U] = buf[i];
                m_tail++;
            }
        } else {
            /* 单字节或批量读取（混合测试 peek 与 skip） */
            uint16_t used = (uint16_t)(m_tail - m_head);
            uint16_t len = (uint16_t)((rnd32() % 30U) + 1U);
            if (len > used) {
                len = used;
            }
            if (op == 1U) {
                uint16_t got = ring_buffer_read(&rb, tmp, len);
                assert(got == len);
                for (uint16_t i = 0; i < got; i++) {
                    assert(tmp[i] == model[m_head & 63U]);
                    m_head++;
                }
            } else {
                uint16_t sk = len / 2U;
                assert(ring_buffer_skip(&rb, sk) == sk);
                m_head = (uint16_t)(m_head + sk);
            }
        }
        assert(ring_buffer_used(&rb) == (uint16_t)(m_tail - m_head));
    }
}

int main(void)
{
    test_init();
    test_put_get_and_full();
    test_bulk_and_wrap();
    test_random_against_model();

    printf("ring_buffer_test: ALL PASS\n");
    return 0;
}
