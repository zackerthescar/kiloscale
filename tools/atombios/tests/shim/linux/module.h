#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
#define printk(...) printf(__VA_ARGS__)
#define KERN_DEBUG ""
#define pr_info(...) printf(__VA_ARGS__)
#define DRM_ERROR(...) printf("DRM_ERROR: " __VA_ARGS__)
#define udelay(x) do{}while(0)
#define mdelay(x) do{}while(0)
#define msleep(x) do{}while(0)
#define GFP_KERNEL 0
#define kcalloc(n,s,f) calloc(n,s)
#define kzalloc(s,f) calloc(1,s)
#define kzalloc_obj(t) ((t*)calloc(1,sizeof(t)))
#define kfree(p) free(p)
#define jiffies 0UL
#define time_after(a,b) 0
#define jiffies_to_msecs(x) (x)
#define drm_can_sleep() 0
#define str_yes_no(x) ((x)?"yes":"no")
#define cpu_to_le32(x) (x)
#define cpu_to_le16(x) (x)
#define le16_to_cpu(x) (x)
#define le32_to_cpu(x) (x)
#define get_unaligned_le32(p) (*(uint32_t*)(p))
struct mutex {int x;};
#define mutex_lock(m) do{}while(0)
#define mutex_unlock(m) do{}while(0)

#define DRM_DEBUG(...) do{}while(0)
