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

// JIT 生成出来的代码最终会被当作 C 函数调用，返回值是 int。
typedef int (*jit_entry_t)(void);

// 解析后的表达式。
// 例子：5-3+9 会被拆成 initial=5, ops={'-', '+'}, numbers={3, 9}。
typedef struct {
    int initial;
    int numbers[MAX_EXPR_OPS];
    char ops[MAX_EXPR_OPS];
    int op_count;
} expression_t;

// PSRAM JIT 代码池。
// write_base 用来写入机器码，exec_base 用来执行同一块物理内存里的机器码。
typedef struct {
    uint8_t *write_base;
    uint8_t *exec_base;
    size_t size;
} jit_pool_t;

// 解释器故意不直接写 result += b，而是调用提前准备好的 add/sub 函数。
// 这样学生能清楚看到“解释运行 = 看懂一个操作符，就调用对应函数”。
static int add_func(int a, int b)
{
    return a + b;
}

static int sub_func(int a, int b)
{
    return a - b;
}

// 跳过输入里的空格，让 "5 - 3 + 9" 也能被解析。
static void skip_spaces(const char **p)
{
    while (**p && isspace((unsigned char)**p)) {
        (*p)++;
    }
}

// 读取一个十进制非负整数。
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

// 把串口输入的字符串解析成 expression_t。
// 本课只支持从左到右的加减法，不引入乘除和优先级，避免干扰 JIT 主线。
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

        if (expr->op_count >= MAX_EXPR_OPS) {
            return false;
        }

        char op = 0;
        if (*p == '+') {
            // 看到 +，就把这一项记录为 add。
            op = '+';
            p++;
        } else if (*p == '-') {
            // 看到 -，就把这一项记录为 sub。
            op = '-';
            p++;
        } else {
            // 其他字符都不是本课支持的运算符。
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

// 本教学 JIT 只生成 movi.n 和 addi 两类简单指令，所以立即数范围有限。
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

// 解释执行：逐个操作符调用 add_func 或 sub_func。
// verbose=true 时打印每一步，bench 模式下关闭打印，避免串口输出影响计时。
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

// 把 write_base 侧地址转换成 exec_base 侧地址，页内偏移保持不变。
static uint8_t *jit_exec_for(const jit_pool_t *pool, const void *write_ptr)
{
    uintptr_t offset = (uintptr_t)write_ptr - (uintptr_t)pool->write_base;
    return pool->exec_base + offset;
}

// 创建 JIT 代码池：
// 1. 从 PSRAM 分配可写页。
// 2. 查询这页的物理地址。
// 3. 给同一物理页再建立一个可执行映射。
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

// 写入 1 个机器码字节，并把输出指针向后移动。
static void emit_u8(uint8_t **out, uint8_t value)
{
    *(*out)++ = value;
}

// Xtensa windowed ABI 函数入口：entry a1, 32。
static void emit_entry(uint8_t **out)
{
    emit_u8(out, 0x36);
    emit_u8(out, 0x41);
    emit_u8(out, 0x00);
}

// Xtensa windowed ABI 函数返回：retw.n。
static void emit_retw(uint8_t **out)
{
    emit_u8(out, 0x1d);
    emit_u8(out, 0xf0);
}

// 生成 movi.n a2, value。
// a2 是 Xtensa C ABI 的返回值寄存器，所以初始数字直接放进 a2。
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

// 生成 addi a2, a2, imm。
// 加法用正立即数，减法用负立即数。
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

// 提交刚写好的机器码：
// 1. D-cache 写回到 PSRAM。
// 2. I-cache 对 exec alias 做失效。
// 3. isync 同步取指流水线。
// 最后返回可以直接调用的函数指针。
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

// 把表达式翻译成 Xtensa 机器码。
// 例子 5-3+9：
//   entry a1,32
//   movi.n a2,5
//   addi a2,a2,-3
//   addi a2,a2,9
//   retw.n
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

// benchmark 模式：
// JIT 只编译一次，之后解释器和 JIT 各执行 1000 次。
// 这样比较的是“执行时间”，不把 JIT 编译成本混在一起。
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
    // 关闭标准输入输出缓冲，让串口终端交互更及时。
    // 不关缓冲的话，printf 可能攒一会儿才显示，教学演示时会感觉“卡住”。
    setvbuf(stdin, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);

    ESP_LOGI(TAG, "L041 add/sub interpreter + JIT demo");

    // 先创建一块可以执行机器码的 PSRAM JIT 池。
    // 后面每次输入表达式，都会把新生成的机器码写进这块池子。
    jit_pool_t pool;
    ESP_ERROR_CHECK(jit_pool_create(&pool));

    // 打印串口使用说明。
    // 普通表达式用于看“解释器步骤 + JIT 结果”。
    // bench: 前缀用于看“解释器执行时间 vs JIT 执行时间”。
    printf("\n");
    printf("L041 JIT add/sub demo for ESP32-S3\n");
    printf("Input examples: 5-3+9, 10+2-4, 7+8\n");
    printf("Benchmark example: bench:1+3+6\n");
    printf("Tiny JIT limit: first number 0..95, later numbers 0..127.\n\n");

    // 串口输入缓冲区。
    // 这里不做复杂命令行编辑，只读取一整行，例如 "5-3+9"。
    char line[96];
    while (true) {
        // 每一轮都提示用户输入表达式。
        printf("expr> ");
        fflush(stdout);

        // fgets 会从串口读到换行符为止。
        // 如果暂时没有输入，就让 FreeRTOS 休息一下，再继续等。
        if (fgets(line, sizeof(line), stdin) == NULL) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        // 默认是普通教学模式。
        // 如果前缀是 bench:，就切到性能测试模式。
        char *input = line;
        bool is_bench = false;
        // 输入 bench:1+3+6 时进入性能测试模式。
        // 普通输入 5-3+9 时进入教学演示模式。
        if (strncmp(input, "bench:", 6) == 0) {
            is_bench = true;
            input += 6;
        }

        // 第一步：把字符串解析成 expression_t。
        // 例如 "5-3+9" 解析成：
        //   initial = 5
        //   ops     = {'-', '+'}
        //   numbers = {3, 9}
        expression_t expr;
        if (!parse_expression(input, &expr)) {
            printf("Parse error. Use numbers with + and -, for example: 5-3+9\n\n");
            continue;
        }

        // 第二步：检查这个表达式能不能用本课的“迷你 JIT”表示。
        // 因为我们只生成 movi.n 和 addi，所以数字范围不能太大。
        if (!expression_fits_tiny_jit(&expr)) {
            printf("This teaching JIT only supports small immediates. Try: 5-3+9\n\n");
            continue;
        }

        // benchmark 模式：
        // 不打印每一步解释过程，而是解释器/JIT 各运行 1000 次并计时。
        if (is_bench) {
            run_benchmark(&pool, &expr);
            continue;
        }

        // 普通模式第一段：解释执行。
        // 这里会真的调用 add_func/sub_func，并把每一步打印出来。
        int interpreter_result = run_interpreter(&expr, true);

        // 普通模式第二段：JIT 编译。
        // build_jit_code 会把表达式翻译成机器码，写入 PSRAM，并返回函数指针。
        jit_entry_t entry = NULL;
        size_t jit_len = 0;
        esp_err_t err = build_jit_code(&pool, &expr, &entry, &jit_len);
        if (err != ESP_OK) {
            printf("JIT build failed: %s\n\n", esp_err_to_name(err));
            continue;
        }

        // 普通模式第三段：执行 JIT 生成的函数。
        // 这一步 CPU 会从 PSRAM exec alias 取指执行。
        int jit_result = entry();
        printf("JIT result = %d\n", jit_result);

        // 最后比较解释器和 JIT 的结果。
        // 两边一致，说明“解释执行”和“动态生成机器码执行”语义相同。
        if (interpreter_result == jit_result) {
            printf("PASS: interpreter result == JIT result == %d\n\n", jit_result);
        } else {
            printf("FAIL: interpreter=%d JIT=%d\n\n", interpreter_result, jit_result);
        }
    }
}
