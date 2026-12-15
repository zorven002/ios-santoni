#include "commands.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <mach/mach_time.h>
static uint64_t command_now_us(void)
{
    static mach_timebase_info_data_t tb;
    if(!tb.denom)mach_timebase_info(&tb);
    return (mach_absolute_time()*tb.numer)/(tb.denom*1000ull);
}
#endif
#define CMD_DEPTH 8u
#define CMD_NODES 4096u
struct command_copy {
    struct sgfx_bo *source,*mirror;
    uint32_t *words;
    uint32_t mirror_bytes;
    bool root,has_code,has_data;
};
struct command_interval {uint32_t copy,offset,bytes;};
struct command_reloc {uint32_t *low,copy,offset,flags;};
struct command_walk {
    struct sgfx_client *client;
    struct sgfx_command_result *result;
    uint32_t handle_count,copy_count,depth,nodes,words,relocs,data_count,gen;
    struct sgfx_bo *handle_bos[SGPU_GRAPHICS_UAPI_HANDLES];
    struct sgfx_bo *va_bos[SGPU_GRAPHICS_UAPI_HANDLES];
    uint32_t *scratch_words[SGPU_GRAPHICS_UAPI_IBS];
    uint32_t scratch_cap[SGPU_GRAPHICS_UAPI_IBS];
    struct command_copy copy[SGPU_GRAPHICS_UAPI_IBS];
    struct command_interval active[CMD_DEPTH],visited[CMD_NODES];
    struct command_interval data[CMD_NODES];
    struct command_reloc reloc[CMD_NODES];
};
static void command_walk_free(void *ptr)
{
    struct command_walk *w=ptr;
    if(!w)return;
    for(unsigned i=0;i<SGPU_GRAPHICS_UAPI_IBS;i++)free(w->scratch_words[i]);
    free(w);
}
static bool command_fail(struct command_walk *w,uint32_t error)
{if(!w->result->error)w->result->error=error;return false;}
static void command_sort_va(struct sgfx_bo **arr,uint32_t n)
{
    static const uint32_t gaps[5]={109u,41u,19u,5u,1u};
    for(unsigned g=0;g<5u;g++) {
        uint32_t gap=gaps[g];
        for(uint32_t i=gap;i<n;i++) {
            struct sgfx_bo *v=arr[i];
            uint32_t va=v->gpu_va,j=i;
            while(j>=gap && arr[j-gap]->gpu_va>va) {arr[j]=arr[j-gap];j-=gap;}
            arr[j]=v;
        }
    }
}
static struct sgfx_bo *command_find_va(const struct command_walk *w,uint32_t va,uint32_t bytes)
{
    uint32_t lo=0,hi=w->handle_count;
    while(lo<hi) {
        uint32_t mid=lo+((hi-lo)>>1);
        if(w->va_bos[mid]->gpu_va<=va)lo=mid+1u;
        else hi=mid;
    }
    if(!lo)return NULL;
    struct sgfx_bo *b=w->va_bos[lo-1u];
    uint32_t off=va-b->gpu_va;
    if(off>=b->bytes || (bytes && bytes>b->bytes-off))return NULL;
    return b;
}
static uint32_t command_copy(struct command_walk *w,struct sgfx_bo *bo)
{
    if(bo && bo->copy_gen==w->gen)return bo->copy_idx;
    if(w->copy_count==SGPU_GRAPHICS_UAPI_IBS || !bo || !bo->cpu || !bo->bytes ||
        bo->bytes>w->client->info[7] || bo->bytes>UINT32_MAX-4 || (bo->bytes&3)) {command_fail(w,SGFX_CMD_LIMIT);return UINT32_MAX;}
    unsigned i=w->copy_count;
    uint32_t need=bo->bytes+4u;
    if(w->scratch_cap[i]<need) {
        uint32_t alloc_sz=(need+4095u)&~4095u;
        if(alloc_sz<need)alloc_sz=need;
        uint32_t *nb=realloc(w->scratch_words[i],(size_t)alloc_sz);
        if(!nb) {command_fail(w,SGFX_CMD_MEMORY);return UINT32_MAX;}
        w->scratch_words[i]=nb;w->scratch_cap[i]=alloc_sz;
    }
    uint32_t *words=w->scratch_words[i];
    memcpy(words,bo->cpu,bo->bytes);
    w->copy_count++;
    w->copy[i]=(struct command_copy){bo,NULL,words,bo->bytes,false,false,false};
    bo->copy_gen=w->gen;bo->copy_idx=i;
    return i;
}
static uint32_t command_parity(uint32_t value)
{uint32_t p=1;for(;value;value>>=1)p^=value&1;return p;}
static bool command_header(uint32_t h,uint32_t *type,uint32_t *op,uint32_t *count)
{
    *type=h>>28;
    if(*type==4) {
        *count=h&127;*op=(h>>8)&0x3ffff;
        return *count && h==(0x40000000u|*count|(command_parity(*count)<<7)|(*op<<8)|(command_parity(*op)<<27));
    }
    if(*type==7) {
        *count=h&0x3fff;*op=(h>>16)&127;
        return h==(0x70000000u|*count|(command_parity(*count)<<15)|(*op<<16)|(command_parity(*op)<<23));
    }
    return false;
}
static bool command_walk(struct command_walk *,uint32_t,uint32_t,uint32_t);
static bool command_child(struct command_walk *w,uint32_t *low,uint32_t high,uint32_t words)
{
    if(high || !words || words>w->client->info[7]/4 || (*low&3))return command_fail(w,SGFX_CMD_ADDRESS);
    uint32_t bytes=words*4;
    struct sgfx_bo *bo=command_find_va(w,*low,bytes);
    if(!bo)return command_fail(w,SGFX_CMD_ADDRESS);
    uint32_t copy=command_copy(w,bo),offset=*low-bo->gpu_va;
    if(copy==UINT32_MAX)return false;
    if(w->relocs==CMD_NODES)return command_fail(w,SGFX_CMD_LIMIT);
    w->reloc[w->relocs++]=(struct command_reloc){low,copy,offset,0};
    return command_walk(w,copy,offset,bytes);
}
/* Mesa25.0.7 fd5_program.c/fd5_emit.c, and adreno_pm4.xml CP_LOAD_STATE4:
 * shader units are16 64-bit instructions (ir3_compiler.c instr_align=16);
 * constants are vec4s. These are size/relocation checks, not IR3 validation.
 * Data is never parsed as PM4 or overwritten to manufacture a NOP root. */
static bool command_blob(struct command_walk *w,uint32_t *low,uint32_t high,uint32_t bytes,uint32_t flags)
{
    if(high || (*low&3)!=flags)return command_fail(w,SGFX_CMD_ADDRESS);
    uint32_t va=*low&~3u;
    struct sgfx_bo *bo=command_find_va(w,va,bytes);
    if(!bo)return command_fail(w,SGFX_CMD_ADDRESS);
    uint32_t offset=va-bo->gpu_va;
    if(!bytes) {
        bytes=bo->bytes-offset; /* SP shader object: protect the entire remaining BO. */
        if(bytes<128)return command_fail(w,SGFX_CMD_ADDRESS);
    }
    uint32_t copy=command_copy(w,bo);
    if(copy==UINT32_MAX)return false;
    if(w->data_count==CMD_NODES || w->relocs==CMD_NODES)return command_fail(w,SGFX_CMD_LIMIT);
    if(w->copy[copy].has_code) {
        for(unsigned i=0;i<w->nodes;i++)if(w->visited[i].copy==copy &&
            offset<w->visited[i].offset+w->visited[i].bytes && w->visited[i].offset<offset+bytes)
            return command_fail(w,SGFX_CMD_PACKET);
    }
    w->copy[copy].has_data=true;
    w->data[w->data_count++]=(struct command_interval){copy,offset,bytes};
    w->reloc[w->relocs++]=(struct command_reloc){low,copy,offset,flags};
    return true;
}
static bool command_state4(struct command_walk *w,uint32_t *p,uint32_t count)
{
    if(count<3 || (p[0]&0xc000u) || p[2])return command_fail(w,SGFX_CMD_PACKET);
    uint32_t source=(p[0]>>16)&3,block=(p[0]>>18)&15,units=p[0]>>22,type=p[1]&3;
    uint32_t destination=p[0]&0x3fff;
    if(block==0 || block==4) {
        /* Pinned Mesa fd5_emit.c emit_textures: direct VS/FS samplers have
         * four words/unit, texture descriptors twelve. Only descriptors are
         * immutable command state; pixel BOs remain same-owner resources.
         * Never copy an entire surface into the small private IB allocation. */
        if(source || destination || !units || units>16 || type>1 || p[1]!=type ||
            count!=3+units*(type?12u:4u))return command_fail(w,SGFX_CMD_PACKET);
        if(!type)return true;
        for(unsigned unit=0;unit<units;unit++) {
            const uint32_t *texture=&p[3+unit*12];
            /* a5xx.xml TEX_CONST4 low5 bits are alignment, CONST5 bits0..16
             * are BASE_HI, while upper bits hold DEPTH (not address flags).
             * Full format/tiling/layer/pitch bounds belong to kernel policy. */
            if((texture[4]&31u) || (texture[5]&0x1ffffu))return command_fail(w,SGFX_CMD_ADDRESS);
            if(!command_find_va(w,texture[4],0))return command_fail(w,SGFX_CMD_ADDRESS);
        }
        return true;
    }
    if(!units || (block!=8 && block!=12) || type>1 ||
        units>0x4000u-destination || (!type && destination))return command_fail(w,SGFX_CMD_PACKET);
    uint32_t bytes=units*(type?16u:128u);
    if(source==0) {
        /* The initial Mesa recipe uses indirect shaders. Inline constants
         * already belong to the private command snapshot. */
        return type==1 && p[1]==1 && count==3+bytes/4?true:command_fail(w,SGFX_CMD_PACKET);
    }
    if(source!=2 || count!=3 || bytes>w->client->info[7] ||
        (!type && (p[1]&127u)) || (type && ((destination|units)&3)))
        return command_fail(w,SGFX_CMD_PACKET);
    return command_blob(w,&p[1],p[2],bytes,type);
}
static bool command_registers(struct command_walk *w,uint32_t reg,uint32_t *p,uint32_t count)
{
    /* A505 register WORD indices from Mesa's a5xx.xml. Only the two
     * shader-object pointers are relocated; the kernel checks all registers. */
    for(unsigned i=0;i<count;i++) {
        uint32_t current=reg+i;
        if(current==0xe5ad || current==0xe5c4)return command_fail(w,SGFX_CMD_PACKET);
        if(current==0xe5ac || current==0xe5c3) {
            if(i+1>=count || (p[i]&127u) || !command_blob(w,&p[i],p[i+1],0,0))
                return command_fail(w,SGFX_CMD_ADDRESS);
            i++;
        }
    }
    return true;
}
static bool command_walk(struct command_walk *w,uint32_t copy,uint32_t offset,uint32_t bytes)
{
    struct command_copy *c=&w->copy[copy];
    if((offset|bytes)&3 || !bytes || offset>c->source->bytes || bytes>c->source->bytes-offset)
        return command_fail(w,SGFX_CMD_INPUT);
    if(w->depth==CMD_DEPTH || w->nodes==CMD_NODES || bytes/4>w->client->info[7]/4*SGPU_GRAPHICS_UAPI_IBS-w->words)
        return command_fail(w,SGFX_CMD_LIMIT);
    for(unsigned i=0;i<w->depth;i++)if(w->active[i].copy==copy &&
        offset<w->active[i].offset+w->active[i].bytes && w->active[i].offset<offset+bytes)
        return command_fail(w,SGFX_CMD_CYCLE);
    if(c->has_data) {
        for(unsigned i=0;i<w->data_count;i++)if(w->data[i].copy==copy &&
            offset<w->data[i].offset+w->data[i].bytes && w->data[i].offset<offset+bytes)
            return command_fail(w,SGFX_CMD_PACKET);
    }
    c->has_code=true;
    struct command_interval interval={copy,offset,bytes};
    w->active[w->depth++]=interval;w->visited[w->nodes++]=interval;w->words+=bytes/4;
    uint32_t *p=c->words+offset/4;
    for(unsigned pos=0;pos<bytes/4;) {
        uint32_t type,op,count;
        if(!command_header(p[pos],&type,&op,&count) || count>bytes/4-pos-1)return command_fail(w,SGFX_CMD_PACKET);
        uint32_t *payload=&p[pos+1];
        if(type==4) {
            if(!command_registers(w,op,payload,count))return false;
        } else if(op==0x30) {
            if(!command_state4(w,payload,count))return false;
        } else if(op==0x37 || op==0x3f) {
            if(count!=3)return command_fail(w,SGFX_CMD_PACKET);
            if(!command_child(w,&payload[0],payload[1],payload[2]))return false;
        } else if(type==7 && op==0x43) {
            if(!count || count%3)return command_fail(w,SGFX_CMD_PACKET);
            for(unsigned i=0;i<count;i+=3) {
                uint32_t control=payload[i],words=control&0xffff;
                if(control&~0x1f0fffffu)return command_fail(w,SGFX_CMD_PACKET);
                if((control&(3u<<17)) || !words) {
                    if(words || payload[i+1] || payload[i+2])return command_fail(w,SGFX_CMD_PACKET);
                } else if(!command_child(w,&payload[i+1],payload[i+2],words))return false;
            }
        } else if(type==7 && (op==0x57 || op==0x3a || op==0x32)) {
            return command_fail(w,SGFX_CMD_PACKET); /* unsupported conditional/chain command pointers */
        }
        /* Kernel policies still check every register/opcode/data address and
         * shader. Direct VS/FS texture framing above is not content approval;
         * indirect textures, UBO/SSBO and other state blocks remain refused. */
        pos+=count+1;
    }
    w->depth--;return true;
}
static bool command_nop_root(struct command_walk *w,uint32_t copy,uint32_t *offset)
{
    uint32_t at=0,end=w->copy[copy].source->bytes;
    bool has_code=w->copy[copy].has_code,has_data=w->copy[copy].has_data;
    while(at<end) {
        uint32_t next=at;
        if(has_code)for(unsigned i=0;i<w->nodes;i++)if(w->visited[i].copy==copy &&
            at<w->visited[i].offset+w->visited[i].bytes && w->visited[i].offset<at+4)
            if(next<w->visited[i].offset+w->visited[i].bytes)next=w->visited[i].offset+w->visited[i].bytes;
        if(has_data)for(unsigned i=0;i<w->data_count;i++)if(w->data[i].copy==copy &&
            at<w->data[i].offset+w->data[i].bytes && w->data[i].offset<at+4)
            if(next<w->data[i].offset+w->data[i].bytes)next=w->data[i].offset+w->data[i].bytes;
        if(next==at) {w->copy[copy].words[at/4]=0x70108000u;*offset=at;return true;}
        at=next;
    }
    /* A data-only BO can be fully occupied. Append the synthetic NOP in a
     * fresh mirror byte span instead of corrupting shader/constant bytes. */
    if((uint64_t)end+4>w->client->info[7])return command_fail(w,SGFX_CMD_LIMIT);
    w->copy[copy].words[end/4]=0x70108000u;w->copy[copy].mirror_bytes=end+4;*offset=end;return true;
}
uint32_t sgfx_submit_commands(struct sgfx_client *c,const struct sgpu_graphics_wire_ib *roots,uint32_t nr,
    const uint32_t *handles,uint32_t nh,struct sgfx_command_result *result)
{
    if(!result)return 0;
    memset(result,0,sizeof(*result));
    if(!c || !c->initialized || c->failed || c->closed || !roots || !handles || !nr || nr>SGPU_GRAPHICS_UAPI_IBS ||
        !nh || nh>SGPU_GRAPHICS_UAPI_HANDLES) {result->error=SGFX_CMD_INPUT;return 0;}
#if defined(__APPLE__)
    uint64_t t_w0=command_now_us();
#endif
    if(c->submitted!=c->completed && !sgfx_wait(c,c->submitted)) {result->error=SGFX_CMD_IO;return 0;}
#if defined(__APPLE__)
    uint64_t t_start=command_now_us();
#endif
    struct command_walk *w=c->cmd_state;
    if(!w) {
        w=calloc(1,sizeof(*w));
        if(!w) {result->error=SGFX_CMD_MEMORY;return 0;}
        c->cmd_state=w;c->cmd_free=command_walk_free;
    }
    if(++c->cmd_gen==0u) {
        for(unsigned i=0;i<SGFX_CLIENT_BOS;i++) {c->bo[i].cmd_seen=0;c->bo[i].copy_gen=0;}
        c->cmd_gen=1u;
    }
    uint32_t gen=c->cmd_gen;
    w->client=c;w->result=result;w->handle_count=nh;w->gen=gen;
    w->copy_count=0;w->depth=0;w->nodes=0;w->words=0;w->relocs=0;w->data_count=0;
    struct sgpu_graphics_wire_ib input[SGPU_GRAPHICS_UAPI_IBS],output[SGPU_GRAPHICS_UAPI_IBS];
    uint32_t ids[SGPU_GRAPHICS_UAPI_HANDLES],root_copy[SGPU_GRAPHICS_UAPI_IBS],count=nr,seq=0;
    memcpy(input,roots,nr*sizeof(*roots));memcpy(ids,handles,nh*sizeof(*handles));
    for(unsigned i=0;i<nh;i++) {
        struct sgfx_bo *b=sgfx_lookup(c,ids[i]);
        if(!b || b->cmd_seen==gen) {command_fail(w,SGFX_CMD_INPUT);goto done;}
        b->cmd_seen=gen;
        w->handle_bos[i]=b;
        w->va_bos[i]=b;
    }
    if(nh>1u)command_sort_va(w->va_bos,nh);
    for(unsigned i=0;i<nr;i++) {
        struct sgfx_bo *bo=sgfx_lookup(c,input[i].handle);
        if(!bo || bo->cmd_seen!=gen) {command_fail(w,SGFX_CMD_INPUT);goto done;}
        root_copy[i]=command_copy(w,bo);
        if(root_copy[i]==UINT32_MAX)goto done;
        w->copy[root_copy[i]].root=true;
    }
    for(unsigned i=0;i<nr;i++)if(!command_walk(w,root_copy[i],input[i].offset,input[i].bytes))goto done;
    if(nh+w->copy_count>SGPU_GRAPHICS_UAPI_HANDLES) {command_fail(w,SGFX_CMD_LIMIT);goto done;}
    for(unsigned i=0;i<w->copy_count;i++)if(!w->copy[i].root) {
        if(count==SGPU_GRAPHICS_UAPI_IBS) {command_fail(w,SGFX_CMD_LIMIT);goto done;}
        uint32_t offset;if(!command_nop_root(w,i,&offset))goto done;
        output[count++]=(struct sgpu_graphics_wire_ib){i,offset,4}; /* copy index until mirrors exist */
    }
    result->command_buffers=w->copy_count;result->roots=count;
    for(unsigned i=0;i<w->copy_count;i++) {
        struct sgfx_bo *m=c->mirror_pool[i];
        if(m && m->bytes<w->copy[i].mirror_bytes) {
            if(!sgfx_free(c,m->handle)) {command_fail(w,SGFX_CMD_IO);goto done;}
            c->mirror_pool[i]=m=NULL;
        }
        if(!m) {
            uint32_t alloc_sz=(w->copy[i].mirror_bytes+4095u)&~4095u;
            if(alloc_sz>(uint32_t)c->info[7])alloc_sz=(uint32_t)c->info[7];
            m=sgfx_new(c,alloc_sz,SGFX_READ);
            if(!m) {command_fail(w,c->failed?SGFX_CMD_IO:SGFX_CMD_MEMORY);goto done;}
            c->mirror_pool[i]=m;
        }
        w->copy[i].mirror=m;
        ids[nh+i]=m->handle;
    }
    for(unsigned i=0;i<w->relocs;i++)*w->reloc[i].low=(w->copy[w->reloc[i].copy].mirror->gpu_va+w->reloc[i].offset)|w->reloc[i].flags;
    for(unsigned i=0;i<w->copy_count;i++) {
        memcpy(w->copy[i].mirror->cpu,w->copy[i].words,w->copy[i].mirror_bytes);
        w->copy[i].mirror->cpu_dirty=true;
    }
    for(unsigned i=0;i<nr;i++)output[i]=(struct sgpu_graphics_wire_ib){w->copy[root_copy[i]].mirror->handle,input[i].offset,input[i].bytes};
    for(unsigned i=nr;i<count;i++)output[i].handle=w->copy[output[i].handle].mirror->handle;
    for(unsigned i=0;i<nh;i++) {
        struct sgfx_bo *b=w->handle_bos[i];
        if(b->bytes>(32u*1024u) && !b->cpu_dirty)ids[i]|=SGPU_GRAPHICS_HANDLE_SKIP_CLEAN;
    }
#if defined(__APPLE__)
    uint64_t t_ioctl=command_now_us();
#endif
    result->sequence=seq=sgfx_submit(c,output,count,ids,nh+w->copy_count);
    if(!seq) {command_fail(w,SGFX_CMD_IO);goto done;}
    result->submitted=true;
    /* Async submit: do not block waiting here; the next submit, BO alloc/free,
     * WAIT_FENCE, or CPU_PREP on a busy BO will synchronize with the GPU. */
#if defined(__APPLE__)
    {
        uint64_t t_end=command_now_us();
        static uint64_t prof_wait_us,prof_cpu_us,prof_ioctl_us,prof_bos,prof_ibs;
        static uint32_t prof_count,prof_total;
        prof_wait_us+=t_start-t_w0;
        prof_cpu_us+=t_ioctl-t_start;
        prof_ioctl_us+=t_end-t_ioctl;
        prof_bos+=nh;
        prof_ibs+=count;
        prof_count++;
        prof_total++;
        if(prof_count>=300u) {
            double inv=1.0/(double)prof_count;
            fprintf(stderr,"UGG CMD: submits=%u avg_total=%.2fms (wait=%.2fms cpu=%.2fms sub=%.2fms) avg_bos=%u avg_ibs=%u\n",
                prof_total,(double)(prof_wait_us+prof_cpu_us+prof_ioctl_us)*inv*0.001,
                (double)prof_wait_us*inv*0.001,(double)prof_cpu_us*inv*0.001,(double)prof_ioctl_us*inv*0.001,
                (unsigned)(prof_bos/prof_count),(unsigned)(prof_ibs/prof_count));
            (void)fflush(stderr);
            prof_wait_us=prof_cpu_us=prof_ioctl_us=prof_bos=prof_ibs=0;prof_count=0;
        }
    }
#endif
done:
    return result->error?0:seq;
}
