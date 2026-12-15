#include "ui_surface.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#if defined(__APPLE__)
#include <mach/mach_time.h>
static uint64_t ui_surf_now_us(void)
{
    static mach_timebase_info_data_t tb;
    if(!tb.denom)mach_timebase_info(&tb);
    return (mach_absolute_time()*tb.numer)/(tb.denom*1000ull);
}
#else
static uint64_t ui_surf_now_us(void) {return 0;}
#endif
static pthread_mutex_t staging_lock=PTHREAD_MUTEX_INITIALIZER;
static uint8_t *staging_buf;
static size_t staging_cap;
static uint64_t prof_finish_us,prof_readback_us;
static uint32_t prof_commits;
void sgfx_ui_commit_prof(uint64_t *finish_us,uint64_t *readback_us,uint32_t *commits)
{
    pthread_mutex_lock(&staging_lock);
    if(finish_us)*finish_us=prof_finish_us;
    if(readback_us)*readback_us=prof_readback_us;
    if(commits)*commits=prof_commits;
    prof_finish_us=0;prof_readback_us=0;prof_commits=0;
    pthread_mutex_unlock(&staging_lock);
}
static uint8_t *staging_acquire(size_t size)
{
    pthread_mutex_lock(&staging_lock);
    if(size>staging_cap) {
        uint8_t *nb=realloc(staging_buf,size);
        if(!nb) {pthread_mutex_unlock(&staging_lock);return NULL;}
        staging_buf=nb;staging_cap=size;
    }
    return staging_buf;
}
static void staging_release(void) {pthread_mutex_unlock(&staging_lock);}
static bool format_supported(uint32_t fmt)
{
    return fmt==SGFX_UI_BGRA || fmt==SGFX_UI_WRAPPED ||
        fmt==SGFX_UI_B3A8 || fmt==SGFX_UI_W30R ||
        fmt==SGFX_UI_A008 || fmt==SGFX_UI_LA08 || fmt==SGFX_UI_RGHA;
}
static size_t format_bpe(uint32_t fmt)
{
    if(fmt==SGFX_UI_A008)return 1u;
    if(fmt==SGFX_UI_LA08)return 2u;
    if(fmt==SGFX_UI_RGHA)return 8u;
    return 4u;
}
bool sgfx_ui_surface_valid(const struct sgfx_ui_surface *s,size_t *packed_bytes)
{
    if(!s || !packed_bytes || !s->base || !s->width || !s->height ||
        !format_supported(s->format) || s->width>4096 || s->height>4096)return false;
    size_t bpe=format_bpe(s->format);
    size_t row_bytes=(size_t)s->width*bpe;
    if(s->stride<row_bytes || s->offset>s->allocation_bytes ||
        s->height>SGFX_UI_MAX_BYTES/s->stride)return false;
    if(bpe>=4u && (s->stride&3u))return false;
    if(!sgfx_ui_plane_fits(s->offset,s->stride,row_bytes,s->height,s->allocation_bytes) ||
        (uintptr_t)s->base>UINTPTR_MAX-s->allocation_bytes)return false;
    if(s->format==SGFX_UI_B3A8) {
        if(!s->alpha_base || s->alpha_stride<s->width ||
            !sgfx_ui_plane_fits(s->alpha_offset,s->alpha_stride,s->width,s->height,s->alpha_allocation_bytes) ||
            (uintptr_t)s->alpha_base>UINTPTR_MAX-s->alpha_allocation_bytes)return false;
        uintptr_t rgb_start=(uintptr_t)s->base+s->offset;
        uintptr_t rgb_end=rgb_start+(size_t)s->stride*(s->height-1u)+row_bytes;
        uintptr_t a_start=(uintptr_t)s->alpha_base+s->alpha_offset;
        uintptr_t a_end=a_start+(size_t)s->alpha_stride*(s->height-1u)+s->width;
        if(rgb_start<a_end && a_start<rgb_end)return false;
    }
    *packed_bytes=(size_t)s->width*s->height*4u;return true;
}
static bool transfer_ops(const struct sgfx_ui_transfer_ops *ops,bool read)
{
    return ops && ops->fence_status && (read?ops->finish && ops->read_rgba:ops->upload_rgba!=NULL);
}
static bool completed_fence(const struct sgfx_ui_transfer_ops *ops,uint32_t *sequence)
{
    uint32_t submitted=0,completed=0;
    if(!ops->fence_status(ops->context,&submitted,&completed) || submitted!=completed)return false;
    *sequence=submitted;return true;
}
static bool ensure_idle_fence(const struct sgfx_ui_transfer_ops *ops,uint32_t *sequence)
{
    if(completed_fence(ops,sequence))return true;
    if(ops->wait_idle && ops->wait_idle(ops->context))return completed_fence(ops,sequence);
    return false;
}
static void decode_row_to_rgba(const struct sgfx_ui_surface *s,unsigned row,uint8_t *dest)
{
    const uint8_t *source=s->base+s->offset+(size_t)row*s->stride;
    if(s->format==SGFX_UI_B3A8 || s->format==SGFX_UI_W30R) {
        const uint8_t *alpha=s->format==SGFX_UI_B3A8?
            (s->alpha_base+s->alpha_offset+(size_t)row*s->alpha_stride):NULL;
        for(unsigned x=0;x<s->width;x++,dest+=4) {
            uint32_t word=0;
            memcpy(&word,source+(size_t)x*4u,sizeof(word));
            sgfx_ui_b3a8_unpack(word,alpha?alpha[x]:0xffu,dest);
        }
    } else if(s->format==SGFX_UI_A008) {
        if(s->gl_format==0x1903u) { /* GL_RED */
            for(unsigned x=0;x<s->width;x++,source++,dest+=4) {
                dest[0]=source[0];dest[1]=0;dest[2]=0;dest[3]=255;
            }
        } else if(s->gl_format==0x1909u) { /* GL_LUMINANCE */
            for(unsigned x=0;x<s->width;x++,source++,dest+=4) {
                dest[0]=source[0];dest[1]=source[0];dest[2]=source[0];dest[3]=255;
            }
        } else { /* GL_ALPHA (default) */
            for(unsigned x=0;x<s->width;x++,source++,dest+=4) {
                dest[0]=0;dest[1]=0;dest[2]=0;dest[3]=source[0];
            }
        }
    } else if(s->format==SGFX_UI_LA08) {
        if(s->gl_type==0x8363u) { /* GL_UNSIGNED_SHORT_5_6_5 */
            for(unsigned x=0;x<s->width;x++,source+=2,dest+=4) {
                uint16_t p=0;memcpy(&p,source,2);
                dest[0]=(uint8_t)(((p>>11)&31u)*255u/31u);
                dest[1]=(uint8_t)(((p>>5)&63u)*255u/63u);
                dest[2]=(uint8_t)((p&31u)*255u/31u);
                dest[3]=255;
            }
        } else if(s->gl_type==0x8033u) { /* GL_UNSIGNED_SHORT_4_4_4_4 */
            for(unsigned x=0;x<s->width;x++,source+=2,dest+=4) {
                uint16_t p=0;memcpy(&p,source,2);
                dest[0]=(uint8_t)(((p>>12)&15u)*17u);dest[1]=(uint8_t)(((p>>8)&15u)*17u);
                dest[2]=(uint8_t)(((p>>4)&15u)*17u);dest[3]=(uint8_t)((p&15u)*17u);
            }
        } else if(s->gl_type==0x8034u) { /* GL_UNSIGNED_SHORT_5_5_5_1 */
            for(unsigned x=0;x<s->width;x++,source+=2,dest+=4) {
                uint16_t p=0;memcpy(&p,source,2);
                dest[0]=(uint8_t)(((p>>11)&31u)*255u/31u);
                dest[1]=(uint8_t)(((p>>6)&31u)*255u/31u);
                dest[2]=(uint8_t)(((p>>1)&31u)*255u/31u);
                dest[3]=(p&1u)?255:0;
            }
        } else if(s->gl_format==0x8227u) { /* GL_RG */
            for(unsigned x=0;x<s->width;x++,source+=2,dest+=4) {
                dest[0]=source[0];dest[1]=source[1];dest[2]=0;dest[3]=255;
            }
        } else { /* GL_LUMINANCE_ALPHA (default) */
            for(unsigned x=0;x<s->width;x++,source+=2,dest+=4) {
                dest[0]=source[0];dest[1]=source[0];dest[2]=source[0];dest[3]=source[1];
            }
        }
    } else if(s->format==SGFX_UI_RGHA) {
        for(unsigned x=0;x<s->width;x++,source+=8,dest+=4) {
            uint16_t h[4];memcpy(h,source,sizeof(h));
            dest[0]=sgfx_ui_f16_to_u8(h[0]);dest[1]=sgfx_ui_f16_to_u8(h[1]);
            dest[2]=sgfx_ui_f16_to_u8(h[2]);dest[3]=sgfx_ui_f16_to_u8(h[3]);
        }
    } else if((s->format==SGFX_UI_WRAPPED && s->alpha_first) ||
        (s->gl_format==0x1908u && s->gl_type==0x8035u)) { /* ABGR */
        for(unsigned x=0;x<s->width;x++,source+=4,dest+=4) {
            dest[0]=source[3];dest[1]=source[2];dest[2]=source[1];dest[3]=source[0];
        }
    } else if(s->gl_format==0x80e1u && s->gl_type==0x8035u) { /* ARGB */
        for(unsigned x=0;x<s->width;x++,source+=4,dest+=4) {
            dest[0]=source[1];dest[1]=source[2];dest[2]=source[3];dest[3]=source[0];
        }
    } else if(s->gl_format==0x1908u) { /* GL_RGBA */
        memcpy(dest,source,(size_t)s->width*4u);
    } else if(s->gl_format==0x1907u) { /* GL_RGB in 4-bpe surface -> RGBX */
        for(unsigned x=0;x<s->width;x++,source+=4,dest+=4) {
            dest[0]=source[0];dest[1]=source[1];dest[2]=source[2];dest[3]=255;
        }
    } else { /* BGRA (default for 'BGRA' and wrapped 4-bpe client surfaces) */
        unsigned x=0;
#if defined(__aarch64__)
        for(;x+16u<=s->width;x+=16u,source+=64,dest+=64) {
            uint8x16x4_t v=vld4q_u8(source);
            uint8x16_t tmp=v.val[0];
            v.val[0]=v.val[2];
            v.val[2]=tmp;
            vst4q_u8(dest,v);
        }
#endif
        for(;x<s->width;x++,source+=4,dest+=4) {
            dest[0]=source[2];dest[1]=source[1];dest[2]=source[0];dest[3]=source[3];
        }
    }
}
static void encode_row_from_rgba(const struct sgfx_ui_surface *s,unsigned row,const uint8_t *source)
{
    uint8_t *dest=s->base+s->offset+(size_t)row*s->stride;
    if(s->format==SGFX_UI_B3A8 || s->format==SGFX_UI_W30R) {
        uint8_t *alpha=s->format==SGFX_UI_B3A8?
            (s->alpha_base+s->alpha_offset+(size_t)row*s->alpha_stride):NULL;
        for(unsigned x=0;x<s->width;x++,source+=4) {
            uint32_t word=sgfx_ui_b3a8_pack(source);
            memcpy(dest+(size_t)x*4u,&word,sizeof(word));
            if(alpha)alpha[x]=source[3];
        }
    } else if(s->format==SGFX_UI_A008) {
        if(s->gl_format==0x1903u || s->gl_format==0x1909u) {
            for(unsigned x=0;x<s->width;x++,source+=4,dest++)dest[0]=source[0];
        } else {
            for(unsigned x=0;x<s->width;x++,source+=4,dest++)dest[0]=source[3];
        }
    } else if(s->format==SGFX_UI_LA08) {
        if(s->gl_format==0x8227u) {
            for(unsigned x=0;x<s->width;x++,source+=4,dest+=2) {dest[0]=source[0];dest[1]=source[1];}
        } else {
            for(unsigned x=0;x<s->width;x++,source+=4,dest+=2) {dest[0]=source[0];dest[1]=source[3];}
        }
    } else if(s->format==SGFX_UI_RGHA) {
        for(unsigned x=0;x<s->width;x++,source+=4,dest+=8) {
            uint16_t h[4]={sgfx_ui_u8_to_f16(source[0]),sgfx_ui_u8_to_f16(source[1]),
                sgfx_ui_u8_to_f16(source[2]),sgfx_ui_u8_to_f16(source[3])};
            memcpy(dest,h,sizeof(h));
        }
    } else if((s->format==SGFX_UI_WRAPPED && s->alpha_first) ||
        (s->gl_format==0x1908u && s->gl_type==0x8035u)) {
        for(unsigned x=0;x<s->width;x++,source+=4,dest+=4) {
            dest[0]=source[3];dest[1]=source[2];dest[2]=source[1];dest[3]=source[0];
        }
    } else if(s->gl_format==0x80e1u && s->gl_type==0x8035u) {
        for(unsigned x=0;x<s->width;x++,source+=4,dest+=4) {
            dest[0]=source[3];dest[1]=source[0];dest[2]=source[1];dest[3]=source[2];
        }
    } else if(s->gl_format==0x1908u) {
        memcpy(dest,source,(size_t)s->width*4u);
    } else {
        unsigned x=0;
#if defined(__aarch64__)
        for(;x+16u<=s->width;x+=16u,source+=64,dest+=64) {
            uint8x16x4_t v=vld4q_u8(source);
            uint8x16_t tmp=v.val[0];
            v.val[0]=v.val[2];
            v.val[2]=tmp;
            vst4q_u8(dest,v);
        }
#endif
        for(;x<s->width;x++,source+=4,dest+=4) {
            dest[0]=source[2];dest[1]=source[1];dest[2]=source[0];dest[3]=source[3];
        }
    }
}
bool sgfx_ui_upload(const struct sgfx_ui_transfer_ops *ops,const struct sgfx_ui_surface *surface)
{
    size_t size=0;
    if(!transfer_ops(ops,false) || !sgfx_ui_surface_valid(surface,&size))return false;
    struct sgfx_ui_surface s=*surface;uint32_t sequence;
    if(!ensure_idle_fence(ops,&sequence))return false;
    /* Fast zero-copy direct upload for non-flipped BGRA / RGBA surfaces. */
    if(ops->upload_direct && !s.flip_y && !s.alpha_first && (s.stride&3u)==0u &&
        (s.format==SGFX_UI_BGRA || s.format==SGFX_UI_WRAPPED)) {
        uint32_t direct_fmt=0u;
        if(s.gl_format==0x1908u && (s.gl_type==0u || s.gl_type==0x1401u))direct_fmt=0x1908u;
        else if((s.gl_format==0u || s.gl_format==0x80e1u) &&
            (s.gl_type==0u || s.gl_type==0x1401u || s.gl_type==0x8367u))direct_fmt=0x80e1u;
        if(direct_fmt!=0u) {
            int rc=ops->upload_direct(ops->context,s.width,s.height,s.stride,direct_fmt,s.base+s.offset);
            if(rc>0)return true;
            if(rc<0)return false;
        }
    }
    uint8_t *pixels=staging_acquire(size);if(!pixels)return false;
    for(unsigned y=0;y<s.height;y++) {
        unsigned row=s.flip_y?s.height-1u-y:y;
        decode_row_to_rgba(&s,row,pixels+(size_t)y*s.width*4u);
    }
    bool ok=ops->upload_rgba(ops->context,s.width,s.height,pixels);
    staging_release();return ok;
}
bool sgfx_ui_commit(const struct sgfx_ui_transfer_ops *ops,const struct sgfx_ui_surface *surface,uint32_t *sequence)
{
    size_t size=0;
    if(!sequence || !transfer_ops(ops,true) || !sgfx_ui_surface_valid(surface,&size))return false;
    struct sgfx_ui_surface s=*surface;uint32_t before=0,prior_completed=0,finished=0,after=0;
    uint64_t t0=ui_surf_now_us();
    if(!ops->fence_status(ops->context,&before,&prior_completed) || prior_completed>before ||
        !ops->finish(ops->context) ||
        !completed_fence(ops,&finished) || finished<before)return false;
    uint64_t t1=ui_surf_now_us();
    /* Fast zero-copy direct BGRA readback straight into IOSurface memory. */
    if(ops->read_bgra && !s.flip_y && !s.alpha_first && (s.stride&3u)==0u &&
        (s.format==SGFX_UI_BGRA || (s.format==SGFX_UI_WRAPPED && (s.gl_format==0u || s.gl_format==0x80e1u)))) {
        int rc=ops->read_bgra(ops->context,s.width,s.height,s.stride,s.base+s.offset);
        if(rc>0) {
            if(ensure_idle_fence(ops,&after) && after>=finished && after!=0) {
                uint64_t t2=ui_surf_now_us();
                pthread_mutex_lock(&staging_lock);
                prof_finish_us+=t1-t0;prof_readback_us+=t2-t1;prof_commits++;
                pthread_mutex_unlock(&staging_lock);
                *sequence=after;return true;
            }
            return false;
        }
        if(rc<0)return false;
    }
    uint8_t *pixels=staging_acquire(size);if(!pixels)return false;
    bool ok=ops->read_rgba(ops->context,s.width,s.height,pixels) &&
        ensure_idle_fence(ops,&after) && after>=finished && after!=0;
    if(ok) {
        for(unsigned y=0;y<s.height;y++) {
            unsigned row=s.flip_y?s.height-1u-y:y;
            encode_row_from_rgba(&s,row,pixels+(size_t)y*s.width*4u);
        }
        uint64_t t2=ui_surf_now_us();
        prof_finish_us+=t1-t0;prof_readback_us+=t2-t1;prof_commits++;
        *sequence=after;
    }
    staging_release();return ok;
}
