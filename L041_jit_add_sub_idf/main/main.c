#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_cache.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mmu_map.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/mmu_types.h"

#define TAG "L041_JIT"

#define JIT_POOL_SIZE CONFIG_MMU_PAGE_SIZE
#define CACHE_LINE_SIZE CONFIG_ESP32S3_INSTRUCTION_CACHE_LINE_SIZE
#define MAX_EXPR_OPS 16
#define JIT_CODE_SIZE 128
#define BENCH_LOOPS 1000

typedef int (*jit_entry_t)(void);

typedef struct {
    int initial;
    int numbers[MAX_EXPR_OPS];
    char ops[MAX_EXPR_OPS];
    int op_count;
} expression_t;

typedef struct {
    uint8_t *write_base;
    uint8_t *exec_base;
    size_t size;
} jit_pool_t;

static int add_func(int a, int b)
{
    return a + b;
}

static int sub_func(int a, int b)
{
    return a - b;
}

static void skip_spaces(const char **p)
{
    while (**p && isspace((unsigned char)**p)) {
        (*p)++;
    }
}

static bool parse_number(const char **p, int *out_value)
{
    skip_spaces(p);
    if (!isdigit((unsigned char)**p)) {
        return false;
    }

    int value = 0;
    while (isdigit((unsigned char)**p)) {
        value = value * 10 + (**p - '0');
        (*p)++;
    }

    *out_value = value;
    return true;
}

static bool parse_expression(const char *text, expression_t *expr)
{
    memset(expr, 0, sizeof(*expr));

    const char *p = text;
    if (!parse_number(&p, &expr->initial)) {
        return false;
    }

    while (true) {
        skip_spaces(&p);
        if (*p == '\0' || *p == '\r' || *p == '\n') {
            return true;
        }

        if (*p != '+' && *p != '-') {
            return false;
        }
        char op = *p++;

        if (expr->op_count >= MAX_EXPR_OPS) {
            return false;
        }

        int value = 0;
        if (!parse_number(&p, &value)) {
            return false;
        }

        expr->ops[expr->op_count] = op;
        expr->numbers[expr->op_count] = value;
        expr->op_count++;
    }
}

static bool expression_fits_tiny_jit(const expression_t *expr)
{
    if (expr->initial < 0 || expr->initial > 95) {
        return false;
    }

    for (int i = 0; i < expr->op_count; i++) {
        int imm = (expr->ops[i] == '+') ? expr->numbers[i] : -expr->numbers[i];
        if (imm < -128 || imm > 127) {
            return false;
        }
    }
    return true;
}

static int run_interpreter(const expression_t *expr, bool verbose)
{
    int result = expr->initial;
    if (verbose) {
        printf("Interpreter steps:\n");
        printf("  start = %d\n", result);
    }

    for (int i = 0; i < expr->op_count; i++) {
        int before = result;
        int value = expr->numbers[i];

        if (expr->ops[i] == '+') {
            result = add_func(result, value);
            if (verbose) {
                printf("  add(%d, %d) = %d\n", before, value, result);
            }
        } else {
            result = sub_func(result, value);
            if (verbose) {
                printf("  sub(%d, %d) = %d\n", before, value, result);
            }
        }
    }
    return result;
}

static uint8_t *jit_exec_for(const jit_pool_t *pool, const void *write_ptr)
{
    uintptr_t offset = (uintptr_t)write_ptr - (uintptr_t)pool->write_base;
    return pool->exec_base + offset;
}

static esp_err_t jit_pool_create(jit_pool_t *pool)
{
    memset(pool, 0, sizeof(*pool));
    pool->size = JIT_POOL_SIZE;

    pool->write_base = heap_caps_aligned_alloc(CONFIG_MMU_PAGE_SIZE,
                                               pool->size,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(pool->write_base != NULL, ESP_ERR_NO_MEM, TAG, "PSRAM allocation failed");

    esp_paddr_t paddr = 0;
    mmu_target_t target = 0;
    ESP_RETURN_ON_ERROR(esp_mmu_vaddr_to_paddr(pool->write_base, &paddr, &target),
                        TAG, "data vaddr to paddr failed");
    ESP_RETURN_ON_FALSE(target == MMU_TARGET_PSRAM0, ESP_ERR_INVALID_STATE,
                        TAG, "allocated buffer is not in PSRAM, target=%d", target);

    void *exec = NULL;
    ESP_RETURN_ON_ERROR(esp_mmu_map(paddr,
                                    pool->size,
                                    MMU_TARGET_PSRAM0,
                                    MMU_MEM_CAP_EXEC | MMU_MEM_CAP_READ | MMU_MEM_CAP_32BIT,
                                    ESP_MMU_MMAP_FLAG_PADDR_SHARED,
                                    &exec),
                        TAG, "exec mmap failed");
    pool->exec_base = (uint8_t *)exec;

    ESP_LOGI(TAG, "JIT pool write=%p exec=%p paddr=0x%08" PRIx32,
             pool->write_base, pool->exec_base, (uint32_t)paddr);
    return ESP_OK;
}

static void emit_u8(uint8_t **out, uint8_t value)
{
    *(*out)++ = value;
}

static void emit_entry(uint8_t **out)
{
    emit_u8(out, 0x36);
    emit_u8(out, 0x41);
    emit_u8(out, 0x00);
}

static void emit_retw(uint8_t **out)
{
    emit_u8(out, 0x1d);
    emit_u8(out, 0xf0);
}

static bool emit_movi_n_a2(uint8_t **out, int value)
{
    if (value < -32 || value > 95) {
        return false;
    }

    uint8_t imm7 = (uint8_t)value & 0x7f;
    emit_u8(out, (uint8_t)(((imm7 >> 4) << 4) | 0x0c));
    emit_u8(out, (uint8_t)(((imm7 & 0x0f) << 4) | 0x02));
    return true;
}

static bool emit_addi_a2(uint8_t **out, int imm)
{
    if (imm < -128 || imm > 127) {
        return false;
    }

    emit_u8(out, 0x22);
    emit_u8(out, 0xc2);
    emit_u8(out, (uint8_t)imm);
    return true;
}

static esp_err_t jit_commit(jit_pool_t *pool, uint8_t *write_ptr, size_t len, jit_entry_t *out_entry)
{
    ESP_RETURN_ON_ERROR(esp_cache_msync(write_ptr,
                                        len,
                                        ESP_CACHE_MSYNC_FLAG_DIR_C2M |
                                            ESP_CACHE_MSYNC_FLAG_TYPE_DATA |
                                            ESP_CACHE_MSYNC_FLAG_UNALIGNED),
                        TAG, "D-cache writeback failed");

    uint8_t *exec_ptr = jit_exec_for(pool, write_ptr);
    uintptr_t inv_start = (uintptr_t)exec_ptr & ~(uintptr_t)(CACHE_LINE_SIZE - 1);
    uintptr_t inv_end = ((uintptr_t)exec_ptr + len + CACHE_LINE_SIZE - 1) &
                        ~(uintptr_t)(CACHE_LINE_SIZE - 1);

    ESP_RETURN_ON_ERROR(esp_cache_msync((void *)inv_start,
                                        inv_end - inv_start,
                                        ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                                            ESP_CACHE_MSYNC_FLAG_TYPE_INST),
                        TAG, "I-cache invalidate failed");

    __asm__ __volatile__("isync" ::: "memory");

    *out_entry = (jit_entry_t)exec_ptr;
    return ESP_OK;
}

static esp_err_t build_jit_code(jit_pool_t *pool, const expression_t *expr, jit_entry_t *out_entry, size_t *out_len)
{
    if (!expression_fits_tiny_jit(expr)) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t code[JIT_CODE_SIZE] = {0};
    uint8_t *out = code;

    emit_entry(&out);
    if (!emit_movi_n_a2(&out, expr->initial)) {
        return ESP_ERR_INVALID_ARG;
    }

    for (int i = 0; i < expr->op_count; i++) {
        int imm = (expr->ops[i] == '+') ? expr->numbers[i] : -expr->numbers[i];
        if (!emit_addi_a2(&out, imm)) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    emit_retw(&out);

    size_t len = (size_t)(out - code);
    memcpy(pool->write_base, code, len);
    *out_len = len;

    printf("JIT bytes:");
    for (size_t i = 0; i < len; i++) {
        printf(" %02x", code[i]);
    }
    printf("\n");

    return jit_commit(pool, pool->write_base, len, out_entry);
}

static void run_benchmark(jit_pool_t *pool, const expression_t *expr)
{
    jit_entry_t entry = NULL;
    size_t jit_len = 0;
    esp_err_t err = build_jit_code(pool, expr, &entry, &jit_len);
    if (err != ESP_OK) {
        printf("JIT build failed: %s\n\n", esp_err_to_name(err));
        return;
    }

    int expected = run_interpreter(expr, false);
    volatile int interpreter_sink = 0;
    volatile int jit_sink = 0;

    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < BENCH_LOOPS; i++) {
        interpreter_sink += run_interpreter(expr, false);
    }
    int64_t t1 = esp_timer_get_time();

    for (int i = 0; i < BENCH_LOOPS; i++) {
        jit_sink += entry();
    }
    int64_t t2 = esp_timer_get_time();

    int64_t interpreter_us = t1 - t0;
    int64_t jit_us = t2 - t1;

    printf("Benchmark loops = %d\n", BENCH_LOOPS);
    printf("Expected result = %d\n", expected);
    printf("Interpreter total = %" PRId64 " us, avg = %.3f us/run\n",
           interpreter_us, (double)interpreter_us / BENCH_LOOPS);
    printf("JIT total         = %" PRId64 " us, avg = %.3f us/run\n",
           jit_us, (double)jit_us / BENCH_LOOPS);
    printf("Sinks: interpreter=%d JIT=%d\n", (int)interpreter_sink, (int)jit_sink);

    if (interpreter_sink == jit_sink) {
        printf("PASS: benchmark results match\n\n");
    } else {
        printf("FAIL: benchmark mismatch\n\n");
    }
}

void app_main(void)
{
    setvbuf(stdin, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);

    ESP_LOGI(TAG, "L041 add/sub interpreter + JIT demo");

    jit_pool_t pool;
    ESP_ERROR_CHECK(jit_pool_create(&pool));

    printf("\n");
    printf("L041 JIT add/sub demo for ESP32-S3\n");
    printf("Input examples: 5-3+9, 10+2-4, 7+8\n");
    printf("Benchmark example: bench:1+3+6\n");
    printf("Tiny JIT limit: first number 0..95, later numbers 0..127.\n\n");

    char line[96];
    while (true) {
        printf("expr> ");
        fflush(stdout);

        if (fgets(line, sizeof(line), stdin) == NULL) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        char *input = line;
        bool is_bench = false;
        if (strncmp(input, "bench:", 6) == 0) {
            is_bench = true;
            input += 6;
        }

        expression_t expr;
        if (!parse_expression(input, &expr)) {
            printf("Parse error. Use numbers with + and -, for example: 5-3+9\n\n");
            continue;
        }

        if (!expression_fits_tiny_jit(&expr)) {
            printf("This teaching JIT only supports small immediates. Try: 5-3+9\n\n");
            continue;
        }

        if (is_bench) {
            run_benchmark(&pool, &expr);
            continue;
        }

        int interpreter_result = run_interpreter(&expr, true);

        jit_entry_t entry = NULL;
        size_t jit_len = 0;
        esp_err_t err = build_jit_code(&pool, &expr, &entry, &jit_len);
        if (err != ESP_OK) {
            printf("JIT build failed: %s\n\n", esp_err_to_name(err));
            continue;
        }

        int jit_result = entry();
        printf("JIT result = %d\n", jit_result);

        if (interpreter_result == jit_result) {
            printf("PASS: interpreter result == JIT result == %d\n\n", jit_result);
        } else {
            printf("FAIL: interpreter=%d JIT=%d\n\n", interpreter_result, jit_result);
        }
    }
}
