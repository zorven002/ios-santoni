/* Reusable userspace BO/IB transport for SantoniGraphics UAPI v1. */
#ifndef SANTONI_GRAPHICS_CLIENT_H
#define SANTONI_GRAPHICS_CLIENT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "santoni_gpu_graphics_uapi.h"
#define SGFX_READ 1u
#define SGFX_WRITE 2u
#define SGFX_CLIENT_BOS 1024u
#define SGFX_BO_HT_SIZE 2048u
#define SGFX_BO_HT_MASK (SGFX_BO_HT_SIZE-1u)
struct sgfx_transport {
    void *context;
    bool (*call)(void *,uint32_t,const uint64_t *,uint32_t,uint64_t *,uint32_t,const void *,size_t);
    bool (*map)(void *,uint32_t,uint8_t **,uint64_t *);
    void (*unmap)(void *,uint32_t,uint8_t *);
    void (*close)(void *);
};
struct sgfx_bo {
    uint32_t handle,gpu_va,bytes,flags;
    uint8_t *cpu;
    bool cpu_dirty,imported;
    uint32_t ext_id;
    uint32_t submit_seen,cmd_seen,msm_seen,copy_gen,copy_idx,last_submit_seq;
};
struct sgfx_client {
    struct sgfx_transport transport;
    uint64_t info[10];
    struct sgfx_bo bo[SGFX_CLIENT_BOS];
    uint16_t bo_ht[SGFX_BO_HT_SIZE];
    uint32_t submitted,completed,submit_gen,cmd_gen,msm_gen;
    bool initialized,failed,closed;
    struct sgfx_bo *mirror_pool[SGPU_GRAPHICS_UAPI_IBS];
    void *cmd_state;
    void (*cmd_free)(void *);
};
bool sgfx_init(struct sgfx_client *,const struct sgfx_transport *);
struct sgfx_bo *sgfx_lookup(struct sgfx_client *,uint32_t);
struct sgfx_bo *sgfx_new(struct sgfx_client *,uint32_t,uint32_t);
struct sgfx_bo *sgfx_import_iosurface(struct sgfx_client *,uint32_t,uint32_t);
bool sgfx_set_surface_fence(struct sgfx_client *,uint32_t,uint32_t);
bool sgfx_free(struct sgfx_client *,uint32_t);
uint32_t sgfx_submit(struct sgfx_client *,const struct sgpu_graphics_wire_ib *,uint32_t,const uint32_t *,uint32_t);
bool sgfx_wait(struct sgfx_client *,uint32_t);
bool sgfx_cpu_prep(struct sgfx_client *,uint32_t);
void sgfx_mark_dirty(struct sgfx_client *,uint32_t);
void sgfx_close(struct sgfx_client *);
#endif
