#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_cache.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mmu_map.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/mmu_types.h"

#define TAG "L040_PLUGIN"

#define PLUGIN_POOL_SIZE CONFIG_MMU_PAGE_SIZE
#define CACHE_LINE_SIZE CONFIG_ESP32S3_INSTRUCTION_CACHE_LINE_SIZE

// Plugin entry ABI: a normal C-callable function that returns int.
// 插件入口 ABI：普通 C 函数指针形式，返回 int。
typedef int (*plugin_entry_t)(void);

typedef struct {
    // Data/write alias in PSRAM. Use this address for memcpy and byte inspection.
    // PSRAM 的 data/write 映射地址。复制机器码、查看字节都只能用这个地址。
    uint8_t *write_base;

    // Instruction/exec alias for the same PSRAM physical page. Only jump here.
    // 同一块 PSRAM 物理页的 instruction/exec 映射地址。这里只用于取指执行。
    uint8_t *exec_base;

    size_t size;
} plugin_pool_t;

/*
 * Xtensa LX7 / windowed ABI:
 *   entry a1, 32
 *   movi.n a2, 42
 *   retw.n
 *
 * Generated with:
 *   xtensa-esp32s3-elf-as + xtensa-esp32s3-elf-objdump
 *
 * This tiny plugin returns 42. It is intentionally position-independent.
 * 这个极小插件返回 42，并且刻意保持位置无关，方便复制到任意 exec alias。
 */
static const uint8_t s_plugin_blob[] = {
    0x36, 0x41, 0x00,
    0x2c, 0xa2,
    0x1d, 0xf0,
};

static uint8_t *plugin_exec_for(const plugin_pool_t *pool, const void *write_ptr)
{
    // Convert a data/write pointer into the matching instruction/exec pointer.
    // 把 data/write 侧指针转换成同一偏移处的 instruction/exec 侧指针。
    uintptr_t offset = (uintptr_t)write_ptr - (uintptr_t)pool->write_base;
    return pool->exec_base + offset;
}

static esp_err_t plugin_pool_create(plugin_pool_t *pool)
{
    memset(pool, 0, sizeof(*pool));
    pool->size = PLUGIN_POOL_SIZE;

    // Allocate one MMU page from PSRAM for the writable side of the plugin pool.
    // 从 PSRAM 分配一整页，作为插件池的可写侧地址。
    pool->write_base = heap_caps_aligned_alloc(CONFIG_MMU_PAGE_SIZE,
                                               pool->size,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(pool->write_base != NULL, ESP_ERR_NO_MEM, TAG, "PSRAM allocation failed");

    esp_paddr_t paddr = 0;
    mmu_target_t target = 0;
    // Find the physical PSRAM page behind the data/write virtual address.
    // 查询 data/write 虚拟地址背后的 PSRAM 物理页。
    ESP_RETURN_ON_ERROR(esp_mmu_vaddr_to_paddr(pool->write_base, &paddr, &target),
                        TAG, "data vaddr to paddr failed");
    ESP_RETURN_ON_FALSE(target == MMU_TARGET_PSRAM0, ESP_ERR_INVALID_STATE,
                        TAG, "allocated buffer is not in PSRAM, target=%d", target);

    void *exec = NULL;
    // Map the same physical PSRAM page again with execute capability.
    // 将同一块 PSRAM 物理页再次映射为可执行地址。
    ESP_RETURN_ON_ERROR(esp_mmu_map(paddr,
                                    pool->size,
                                    MMU_TARGET_PSRAM0,
                                    MMU_MEM_CAP_EXEC | MMU_MEM_CAP_READ | MMU_MEM_CAP_32BIT,
                                    ESP_MMU_MMAP_FLAG_PADDR_SHARED,
                                    &exec),
                        TAG, "exec mmap failed");
    pool->exec_base = (uint8_t *)exec;

    ESP_LOGI(TAG, "pool write=%p exec=%p paddr=0x%08" PRIx32 " size=%u",
             pool->write_base, pool->exec_base, (uint32_t)paddr, (unsigned)pool->size);
    return ESP_OK;
}

static esp_err_t plugin_load(plugin_pool_t *pool, const uint8_t *blob, size_t len, plugin_entry_t *out_entry)
{
    ESP_RETURN_ON_FALSE(len <= pool->size, ESP_ERR_INVALID_SIZE, TAG, "plugin is too large");

    uint8_t *write_ptr = pool->write_base;

    // Write machine code through the data alias. Never write through exec_base.
    // 通过 data alias 写入机器码；不要通过 exec_base 写入。
    memcpy(write_ptr, blob, len);

    // Step 1: write back D-cache so PSRAM physical memory contains the new code.
    // 第一步：写回 D-cache，确保 PSRAM 物理内存里已经是新机器码。
    ESP_RETURN_ON_ERROR(esp_cache_msync(write_ptr,
                                        len,
                                        ESP_CACHE_MSYNC_FLAG_DIR_C2M |
                                            ESP_CACHE_MSYNC_FLAG_TYPE_DATA |
                                            ESP_CACHE_MSYNC_FLAG_UNALIGNED),
                        TAG, "D-cache writeback failed");

    uint8_t *exec_ptr = plugin_exec_for(pool, write_ptr);

    // Step 2: invalidate I-cache on the exec alias. M2C + INST requires alignment.
    // 第二步：在 exec alias 上失效 I-cache。M2C + INST 需要按 cache line 对齐。
    uintptr_t inv_start_addr = (uintptr_t)exec_ptr & ~(uintptr_t)(CACHE_LINE_SIZE - 1);
    uintptr_t inv_end_addr = ((uintptr_t)exec_ptr + len + CACHE_LINE_SIZE - 1) &
                             ~(uintptr_t)(CACHE_LINE_SIZE - 1);

    ESP_RETURN_ON_ERROR(esp_cache_msync((void *)inv_start_addr,
                                        inv_end_addr - inv_start_addr,
                                        ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                                            ESP_CACHE_MSYNC_FLAG_TYPE_INST),
                        TAG, "I-cache invalidate failed");

    // Step 3: synchronize the instruction pipeline after cache maintenance.
    // 第三步：cache 维护完成后同步取指流水线。
    __asm__ __volatile__("isync" ::: "memory");

    // The returned function pointer must be the exec alias, not the write alias.
    // 返回给调用者的函数指针必须是 exec alias，不能是 write alias。
    *out_entry = (plugin_entry_t)exec_ptr;
    ESP_LOGI(TAG, "plugin loaded: write=%p exec=%p len=%u", write_ptr, exec_ptr, (unsigned)len);
    return ESP_OK;
}

void app_main(void)
{
    // Demo entry point / 本课程序入口。
    //
    // This lesson builds the smallest possible "plugin system":
    // 1. Prepare a few bytes of Xtensa machine code.
    // 2. Copy those bytes into PSRAM at runtime.
    // 3. Map the same PSRAM page as executable memory.
    // 4. Cast the executable address to a C function pointer and call it.
    //
    // 本课做的是一个“最小插件系统”：
    // 1. 先准备一小段 Xtensa 机器码。
    // 2. 程序运行时，把这段机器码复制到 PSRAM。
    // 3. 把同一块 PSRAM 物理页再映射成可执行地址。
    // 4. 把可执行地址转换成 C 函数指针，然后直接调用。
    //
    // The goal is not to build a full scripting language here.
    // The key teaching point is: code can be loaded dynamically and executed
    // from PSRAM when the memory mapping and cache synchronization are correct.
    //
    // 这里的目标不是实现复杂脚本语言，而是证明：
    // 只要内存映射和 cache 同步正确，一段运行时写入的机器码
    // 就可以从 PSRAM 里被 CPU 取指执行。
    ESP_LOGI(TAG, "ESP32-S3 PSRAM minimal plugin demo");

    // Step 1 / 第一步：create the plugin code pool / 创建插件代码池。
    //
    // ESP32-S3 separates "writing data" and "fetching instructions".
    // Therefore this demo uses two virtual addresses for the same PSRAM page:
    //
    // pool.write_base:
    //   Data/write alias. Use it for memcpy(), byte writes, and debug dumps.
    //   data/write 侧地址。用它来 memcpy() 写入机器码、查看字节内容。
    //
    // pool.exec_base:
    //   Instruction/exec alias. Use it only as the address to execute from.
    //   instruction/exec 侧地址。只把它当作取指执行的地址。
    //
    // The two virtual addresses look different, but they point to the same
    // physical PSRAM page. This is the core trick of the minimal plugin system.
    //
    // 两个虚拟地址看起来不同，但背后指向同一块 PSRAM 物理页。
    // 这就是本课最小插件系统的核心技巧。
    plugin_pool_t pool;
    ESP_ERROR_CHECK(plugin_pool_create(&pool));

    // Step 2 / 第二步：load the built-in plugin blob / 加载内置插件机器码。
    //
    // s_plugin_blob is not C source code. It is already assembled machine code:
    // s_plugin_blob 不是 C 源码，而是已经汇编好的机器码：
    //
    //   entry a1, 32
    //   movi.n a2, 42
    //   retw.n
    //
    // In the ESP32-S3 windowed ABI, return value goes through register a2.
    // So "movi.n a2, 42" means this tiny plugin returns 42.
    //
    // 在 ESP32-S3 的 windowed ABI 里，函数返回值放在 a2 寄存器。
    // 所以 "movi.n a2, 42" 的意思就是：这个插件函数返回 42。
    //
    // plugin_load() performs three important jobs:
    // 1. Copy machine code through write_base.
    // 2. Synchronize cache: D-cache writeback, I-cache invalidate, then isync.
    // 3. Return a function pointer that points to exec_base, not write_base.
    //
    // plugin_load() 会做三件关键事情：
    // 1. 通过 write_base 把机器码写入 PSRAM。
    // 2. 同步 cache：D-cache 写回、I-cache 失效、最后 isync。
    // 3. 返回 exec_base 侧的函数指针，不能返回 write_base 侧地址。
    plugin_entry_t entry = NULL;
    ESP_ERROR_CHECK(plugin_load(&pool, s_plugin_blob, sizeof(s_plugin_blob), &entry));

    // Step 3 / 第三步：call the dynamically loaded plugin / 调用动态加载的插件。
    //
    // Calling entry() makes the CPU fetch instructions from PSRAM through the
    // executable IBUS mapping. This single line is the main demonstration:
    // normal C code is calling machine code that was loaded at runtime.
    //
    // 调用 entry() 时，CPU 会通过可执行的 IBUS 映射从 PSRAM 取指。
    // 这一行就是最核心的演示：
    // 普通 C 代码调用了“刚刚在运行时加载进去”的机器码。
    int result = entry();

    // Step 4 / 第四步：print the result / 打印执行结果。
    //
    // If the plugin ran correctly, it returns 42.
    // Seeing this log means the whole path worked:
    // PSRAM write -> cache sync -> executable alias -> function call.
    //
    // 如果插件成功执行，会返回 42。
    // 看到这个日志，就说明整条链路已经跑通：
    // PSRAM 写入 -> cache 同步 -> exec alias 取指 -> 函数调用。
    ESP_LOGI(TAG, "plugin returned %d", result);
    ESP_LOGI(TAG, "PASS: code was written through PSRAM data alias and executed through exec alias");

    // Keep the demo task alive / 保持演示任务运行。
    //
    // app_main() could return in ESP-IDF, but keeping the task alive makes the
    // serial monitor output stable for recording and classroom demonstration.
    //
    // 在 ESP-IDF 里 app_main() 返回也可以。
    // 但教学录屏时保持任务运行，串口日志更稳定，也方便学生观察。
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
