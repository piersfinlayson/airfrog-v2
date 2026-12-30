// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// WAMR's os_mmap for ESP-IDF, in place of WAMR's espidf_memmap.c.
//
// Executable mappings, for AOT code loaded into RAM, come from internal
// MALLOC_CAP_EXEC memory. With memory protection on there isn't any, and
// ESP-IDF makes MALLOC_CAP_EXEC a compile error, so only XIP AOT files load.
// Other mappings, a module's linear memory and its AOT data sections, come
// from PSRAM when the board has it, otherwise internal RAM.
#include "platform_api_vmcore.h"
#include "platform_api_extension.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"
#include "soc/ext_mem_defs.h"

static void *
alloc_aligned(size_t size, uint32_t caps)
{
    // heap_caps_malloc aligns to 4. WAMR requires 8. The pointer to free is
    // stored just below the one returned, for os_munmap.
    uint8_t *origin = heap_caps_malloc(size + 4 + sizeof(uintptr_t), caps);
    if (!origin)
        return NULL;
    uint8_t *p = origin + sizeof(uintptr_t);
    if ((uintptr_t)p & 7)
        p += 4;
    ((uintptr_t *)p)[-1] = (uintptr_t)origin;
    memset(p, 0, size);
    return p;
}

void *
os_mmap(void *hint, size_t size, int prot, int flags, os_file_handle file)
{
    if (prot & MMAP_PROT_EXEC) {
#if CONFIG_ESP_SYSTEM_MEMPROT
        return NULL;
#else
        return alloc_aligned(size, MALLOC_CAP_EXEC);
#endif
    }
#if CONFIG_SPIRAM
    void *p = alloc_aligned(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p)
        return p;
#endif
    return alloc_aligned(size, MALLOC_CAP_8BIT);
}

void *
os_mremap(void *old_addr, size_t old_size, size_t new_size)
{
    return os_mremap_slow(old_addr, old_size, new_size);
}

void
os_munmap(void *addr, size_t size)
{
    if (addr)
        heap_caps_free((void *)((uintptr_t *)addr)[-1]);
}

int
os_mprotect(void *addr, size_t size, int prot)
{
    return 0;
}

// The instruction bus address of XIP code loaded from a data bus address, for
// wamr/patches/runtime/.
void *
os_get_ibus_mirror(void *addr)
{
    uintptr_t a = (uintptr_t)addr;
    if (a >= SOC_DRAM_FLASH_ADDRESS_LOW && a < SOC_DRAM_FLASH_ADDRESS_HIGH)
        a = a - SOC_DRAM_FLASH_ADDRESS_LOW + SOC_IRAM_FLASH_ADDRESS_LOW;
    return (void *)a;
}

void
os_dcache_flush(void)
{}

void
os_icache_flush(void *start, size_t len)
{}
