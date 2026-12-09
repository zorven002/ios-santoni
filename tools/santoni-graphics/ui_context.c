#include "ui_context.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#if defined(__APPLE__)
#include <mach/mach_time.h>
static uint64_t ui_ctx_now_us(void)
{
    static mach_timebase_info_data_t tb;
    if(!tb.denom)mach_timebase_info(&tb);
    return (mach_absolute_time()*tb.numer)/(tb.denom*1000ull);
}
#endif
struct imported_texture {uint32_t name,seed,last_used,gl_format,gl_type;size_t resident;void *surface;
    bool inverted,dirty,evicted,target,zero_copy;struct sgfx_ui_context *producer;
    uint32_t surface_id,zc_width,zc_height,zc_stride;
    bool (*bind_fn)(void *,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
    bool (*flush_fn)(void *,uint32_t,uint32_t *);};
struct sgfx_ui_group {
    bool used,live;
    uint32_t references,first_failure,first_slot,frame;
    struct sgfx_ui_surface_ops surface;
    struct imported_texture texture[SGFX_UI_TEXTURES];
    uint16_t tex_slot[1024]; /* 1-based slot index for O(1) find() on GL names < 1024 */
};
struct sgfx_ui_context {
    struct sgfx_ui_macro macro; /* Exact {rctx,dispatch[1036]} GLI prefix. */
    void *object;
    unsigned api;
    bool used,live,owned;
    pthread_t owner;
    struct sgfx_ui_backend backend;
    struct sgfx_ui_surface_ops surface;
    struct sgfx_ui_report report;
    struct sgfx_ui_group *group;
    uint64_t prof_last_us;
    uint32_t prof_last_frame;
    uint32_t prof_src_flush,prof_src_bind,prof_src_refresh,prof_src_other,prof_ref_skip;
};
/* Never recycle macro addresses: late GLI calls cannot resolve to a new object.
 * A destroyed context consumes only this bounded CPU record, not live DMA. */
static struct sgfx_ui_context contexts[SGFX_UI_CONTEXTS];
static struct sgfx_ui_group groups[SGFX_UI_CONTEXTS];
static pthread_mutex_t registry=PTHREAD_MUTEX_INITIALIZER;
static _Thread_local struct sgfx_ui_context *current;
static bool flush(struct sgfx_ui_context *,bool);
static bool known(struct sgfx_ui_context *c)
{
    for(unsigned i=0;i<SGFX_UI_CONTEXTS;i++)if(c==&contexts[i])return c->used;
    return false;
}
static bool owned(struct sgfx_ui_context *c)
{return known(c) && c->live && c->owned && current==c && pthread_equal(c->owner,pthread_self());}
static bool ready(struct sgfx_ui_context *c)
{return owned(c) && !c->report.first_failure && !c->group->first_failure;}
static bool failure(struct sgfx_ui_context *c,unsigned why,uint32_t slot)
{
    if(!c->report.first_failure) {
        c->report.first_failure=why;c->report.first_slot=slot;
        fprintf(stderr,"UGG EAGL: context failure why=%u slot=%u frames=%u seq=%u\n",
            why,slot,c->report.frames,c->report.sequence);
        (void)fflush(stderr);
    }
    if(!c->group->first_failure) {c->group->first_failure=why;c->group->first_slot=slot;}
    return false;
}
static bool group_known(struct sgfx_ui_group *g)
{for(unsigned i=0;i<SGFX_UI_CONTEXTS;i++)if(g==&groups[i])return g->used && g->live;return false;}
static bool surface_valid(const struct sgfx_ui_surface_ops *s)
{return s && s->retain && s->release && s->lock && s->unlock;}
static struct sgfx_ui_group *group_new(const struct sgfx_ui_surface_ops *surface)
{
    for(unsigned i=0;i<SGFX_UI_CONTEXTS;i++)if(!groups[i].used) {
        struct sgfx_ui_group *g=&groups[i];g->used=g->live=true;g->references=1;g->surface=*surface;return g;
    }
    return NULL;
}
static bool group_drop(struct sgfx_ui_group *g)
{
    if(!group_known(g) || !g->references || g->first_failure)return false;
    if(--g->references)return true;
    for(unsigned i=0;i<SGFX_UI_TEXTURES;i++)if(g->texture[i].surface)g->surface.release(g->texture[i].surface);
    memset(g->tex_slot,0,sizeof(g->tex_slot));
    g->live=false;return true;
}
struct sgfx_ui_group *sgfx_ui_group_create(const struct sgfx_ui_surface_ops *surface)
{
    if(!surface_valid(surface))return NULL;
    pthread_mutex_lock(&registry);struct sgfx_ui_group *g=group_new(surface);pthread_mutex_unlock(&registry);return g;
}
bool sgfx_ui_group_retain(struct sgfx_ui_group *g)
{
    pthread_mutex_lock(&registry);bool ok=group_known(g) && !g->first_failure && g->references<UINT32_MAX;
    if(ok)g->references++;pthread_mutex_unlock(&registry);return ok;
}
bool sgfx_ui_group_release(struct sgfx_ui_group *g)
{pthread_mutex_lock(&registry);bool ok=group_drop(g);pthread_mutex_unlock(&registry);return ok;}
static struct sgfx_ui_context *create_context(void *object,unsigned api,
    const struct sgfx_ui_backend *backend,const struct sgfx_ui_surface_ops *surface,
    struct sgfx_ui_group *group,void *const *dispatch)
{
    if(!object || (api!=2 && api!=3) || !backend || !backend->context || !backend->current ||
        !backend->destroy || !backend->select || !backend->restore || !backend->transfer.upload_rgba ||
        !backend->transfer.finish || !backend->transfer.read_rgba || !backend->transfer.fence_status ||
        (!group && !surface_valid(surface)) || !dispatch)return NULL;
    for(unsigned i=0;i<SGFX_UI_SLOTS;i++)if(!dispatch[i])return NULL;
    pthread_mutex_lock(&registry);struct sgfx_ui_context *c=NULL;
    if(group && (!group_known(group) || group->first_failure || group->references==UINT32_MAX))goto done;
    for(unsigned i=0;i<SGFX_UI_CONTEXTS;i++)if(contexts[i].live && contexts[i].object==object)goto done;
    for(unsigned i=0;i<SGFX_UI_CONTEXTS;i++)if(!contexts[i].used) {
        struct sgfx_ui_group *g=group?group:group_new(surface);if(!g)goto done;
        if(group)g->references++;
        c=&contexts[i];c->used=c->live=c->report.live=true;c->object=object;c->api=api;c->group=g;
        c->backend=*backend;c->surface=g->surface;c->macro.context=c;
        memcpy(c->macro.dispatch,dispatch,sizeof(c->macro.dispatch));break;
    }
done:
    pthread_mutex_unlock(&registry);return c;
}
struct sgfx_ui_context *sgfx_ui_context_create(void *object,unsigned api,
    const struct sgfx_ui_backend *backend,const struct sgfx_ui_surface_ops *surface,void *const *dispatch)
{return create_context(object,api,backend,surface,NULL,dispatch);}
struct sgfx_ui_context *sgfx_ui_context_create_in_group(void *object,unsigned api,
    const struct sgfx_ui_backend *backend,struct sgfx_ui_group *group,void *const *dispatch)
{if(!group)return NULL;return create_context(object,api,backend,NULL,group,dispatch);}
struct sgfx_ui_context *sgfx_ui_context_lookup(void *object)
{
    pthread_mutex_lock(&registry);struct sgfx_ui_context *c=NULL;
    if(object)for(unsigned i=0;i<SGFX_UI_CONTEXTS;i++)if(contexts[i].live && contexts[i].object==object) {c=&contexts[i];break;}
    pthread_mutex_unlock(&registry);return c;
}
struct sgfx_ui_macro *sgfx_ui_context_macro(struct sgfx_ui_context *c)
{pthread_mutex_lock(&registry);struct sgfx_ui_macro *m=known(c) && c->live?&c->macro:NULL;pthread_mutex_unlock(&registry);return m;}
unsigned sgfx_ui_context_api(struct sgfx_ui_context *c)
{pthread_mutex_lock(&registry);unsigned api=known(c) && c->live?c->api:0;pthread_mutex_unlock(&registry);return api;}
bool sgfx_ui_context_bind(struct sgfx_ui_context *c)
{
    pthread_mutex_lock(&registry);bool ok=false;
    if(c && (!known(c) || !c->live || c->report.first_failure || c->group->first_failure))goto done;
    if(current==c && (!c || (c->owned && pthread_equal(c->owner,pthread_self())))) {ok=true;goto done;}
    struct sgfx_ui_context *old=current;
    bool old_mine=old && old->live && old->owned && pthread_equal(old->owner,pthread_self());
    if(old_mine && !old->report.first_failure && !old->group->first_failure && !flush(old,true))goto done;
    if(c) {
        bool migrated=c->owned && !pthread_equal(c->owner,pthread_self());
        if(!c->backend.current(c->backend.context,true)) {
            failure(c,SGFX_UI_BIND,0);
            if(old_mine && old!=c && !old->backend.current(old->backend.context,true))failure(old,SGFX_UI_BIND,0);
            goto done;
        }
        if(migrated) {
            static unsigned mig_seen;
            if(++mig_seen<=8) {
                fprintf(stderr,"UGG EAGL: context migrate #%u ctx=%p\n",mig_seen,(void *)c);
                (void)fflush(stderr);
            }
        }
    } else if(old_mine && !old->backend.current(old->backend.context,false)) {failure(old,SGFX_UI_BIND,0);goto done;}
    if(old_mine && old!=c)old->owned=false;
    current=c;
    if(c) {c->owned=true;c->owner=pthread_self();}
    ok=true;
done:
    pthread_mutex_unlock(&registry);return ok;
}
void *sgfx_ui_context_current(void)
{pthread_mutex_lock(&registry);void *object=current && current->live?current->object:NULL;pthread_mutex_unlock(&registry);return object;}
void *sgfx_ui_context_backend(struct sgfx_ui_context *c)
{pthread_mutex_lock(&registry);void *backend=ready(c)?c->backend.context:NULL;pthread_mutex_unlock(&registry);return backend;}
bool sgfx_ui_context_report(struct sgfx_ui_context *c,struct sgfx_ui_report *report)
{pthread_mutex_lock(&registry);bool ok=known(c) && report;if(ok) {*report=c->report;
    report->group_failure=c->group->first_failure;report->group_slot=c->group->first_slot;}
 pthread_mutex_unlock(&registry);return ok;}
bool sgfx_ui_context_fail(struct sgfx_ui_context *c,unsigned why,uint32_t slot)
{pthread_mutex_lock(&registry);if(owned(c) && why)failure(c,why,slot);pthread_mutex_unlock(&registry);return false;}
static struct imported_texture *find(struct sgfx_ui_context *c,uint32_t name)
{
    if(!name)return NULL;
    if(name<1024u) {
        uint16_t slot=c->group->tex_slot[name];
        if(!slot)return NULL;
        struct imported_texture *t=&c->group->texture[slot-1u];
        return t->name==name?t:NULL;
    }
    for(unsigned i=0;i<SGFX_UI_TEXTURES;i++)if(c->group->texture[i].name==name)return &c->group->texture[i];
    return NULL;
}
static bool transfer_ex(struct sgfx_ui_context *c,struct imported_texture *t,bool output,bool force,unsigned src)
{
    /* A peer's unsubmitted work must be synchronized by its own context.
     * Never claim fresh pixels by finishing the wrong thread's GL queue. */
    if(output && t->dirty && t->producer!=c)return failure(c,SGFX_UI_BIND,0);
    struct sgfx_ui_surface surface={0};uint32_t seed=0,saved=0,sequence=0;size_t packed=0;
    if(!c->surface.lock(t->surface,output,&surface,&seed))return failure(c,SGFX_UI_SURFACE,0);
    surface.flip_y=t->inverted;
    surface.gl_format=t->gl_format;
    surface.gl_type=t->gl_type;
    bool selected=false,ok=sgfx_ui_surface_valid(&surface,&packed);
    if(ok && (output || force || seed!=t->seed)) {
        selected=c->backend.select(c->backend.context,t->name,output,&saved);ok=selected;
        if(ok)ok=output?sgfx_ui_commit(&c->backend.transfer,&surface,&sequence):
            sgfx_ui_upload(&c->backend.transfer,&surface);
        if(!ok)failure(c,SGFX_UI_TRANSFER,0);
        if(selected) {bool restored=c->backend.restore(c->backend.context,saved,output);
            if(!restored)c->report.restore_failed=true;
            ok=ok && restored;}
    }
    /* Always unlock a successfully acquired CPU surface, including malformed
     * metadata and select/finish/readback failures. Preserve first failure. */
    bool unlocked=c->surface.unlock(t->surface,output,&seed);
    if(!unlocked)c->report.unlock_failed=true;
    if(!ok || !unlocked)return failure(c,SGFX_UI_TRANSFER,0);
    t->seed=seed;
    t->last_used=c->group->frame;
    if(!output) {t->evicted=false;t->resident=t->target?0:packed;}
    else {
        t->dirty=false;t->producer=NULL;t->target=true;t->resident=0;c->report.frames++;c->report.sequence=sequence;
        if(src==0u)c->prof_src_flush++;
        else if(src==1u)c->prof_src_bind++;
        else if(src==2u)c->prof_src_refresh++;
        else c->prof_src_other++;
#if defined(__APPLE__)
        if(c->report.frames==1) {
            c->prof_last_us=ui_ctx_now_us();c->prof_last_frame=1;
            c->prof_src_flush=c->prof_src_bind=c->prof_src_refresh=c->prof_src_other=c->prof_ref_skip=0;
            sgfx_ui_commit_prof(NULL,NULL,NULL);
        }
#endif
        if(c->report.frames==1 || c->report.frames==10 || (c->report.frames%300u)==0) {
#if defined(__APPLE__)
            if((c->report.frames%300u)==0 && c->report.frames>c->prof_last_frame) {
                uint64_t now_us=ui_ctx_now_us(),fin_us=0,rb_us=0;uint32_t cnt=0;
                sgfx_ui_commit_prof(&fin_us,&rb_us,&cnt);
                uint64_t dt_us=now_us-c->prof_last_us;
                uint32_t df=c->report.frames-c->prof_last_frame;
                c->prof_last_us=now_us;c->prof_last_frame=c->report.frames;
                double avg_frame=df?(double)dt_us/(double)df*0.001:0.0;
                double fps=dt_us?(double)df*1000000.0/(double)dt_us:0.0;
                double avg_fin=cnt?(double)fin_us/(double)cnt*0.001:0.0;
                double avg_rb=cnt?(double)rb_us/(double)cnt*0.001:0.0;
                fprintf(stderr,"UGG EAGL: committed frame=%u seq=%u %ux%u fmt=0x%08x avg_frame=%.2fms (%.1ffps) finish=%.2fms readback=%.2fms src=%u/%u/%u/%u rskip=%u\n",
                    c->report.frames,sequence,surface.width,surface.height,surface.format,avg_frame,fps,avg_fin,avg_rb,
                    c->prof_src_flush,c->prof_src_bind,c->prof_src_refresh,c->prof_src_other,c->prof_ref_skip);
                c->prof_src_flush=c->prof_src_bind=c->prof_src_refresh=c->prof_src_other=c->prof_ref_skip=0;
            } else
#endif
            {
                fprintf(stderr,"UGG EAGL: committed frame=%u seq=%u %ux%u fmt=0x%08x\n",
                    c->report.frames,sequence,surface.width,surface.height,surface.format);
            }
            (void)fflush(stderr);
        }
    }
    return true;
}
static bool transfer(struct sgfx_ui_context *c,struct imported_texture *t,bool output,bool force)
{return transfer_ex(c,t,output,force,3u);}
static bool flush_target(struct sgfx_ui_context *c,struct imported_texture *t,unsigned src)
{
    if(t->zero_copy && t->flush_fn) {
        if(t->producer && t->producer!=c)return failure(c,SGFX_UI_BIND,0);
        uint32_t sequence=0;
        if(!t->flush_fn(c->backend.context,t->surface_id,&sequence))return failure(c,SGFX_UI_TRANSFER,0);
        t->dirty=0;t->producer=NULL;t->target=true;t->resident=0;
        t->last_used=c->group->frame;
        c->report.frames++;c->report.sequence=sequence;
        if(src==0u)c->prof_src_flush++;
        else if(src==1u)c->prof_src_bind++;
        else if(src==2u)c->prof_src_refresh++;
        else c->prof_src_other++;
        if(c->report.frames==1 || c->report.frames==10 || (c->report.frames%300u)==0) {
            fprintf(stderr,"UGG EAGL: zerocopy frame=%u seq=%u %ux%u sid=%u\n",
                c->report.frames,sequence,t->zc_width,t->zc_height,t->surface_id);
            (void)fflush(stderr);
        }
        return true;
    }
    return transfer_ex(c,t,true,false,src);
}
static bool refresh_zerocopy(struct sgfx_ui_context *c,struct imported_texture *t)
{
    struct sgfx_ui_surface surface={0};uint32_t seed=0;size_t packed=0;
    if(!c->surface.lock(t->surface,false,&surface,&seed))return false;
    bool valid=sgfx_ui_surface_valid(&surface,&packed);
    bool unlocked=c->surface.unlock(t->surface,false,&seed);
    if(!valid || !unlocked || !t->bind_fn(c->backend.context,t->name,t->surface_id,
        surface.width,surface.height,surface.stride))return false;
    t->seed=seed;t->zc_width=surface.width;t->zc_height=surface.height;t->zc_stride=surface.stride;
    t->evicted=false;t->resident=0;t->last_used=c->group->frame;
    return true;
}
bool sgfx_ui_context_attach_fmt(struct sgfx_ui_context *c,uint32_t name,void *surface,bool inverted,
    uint32_t gl_format,uint32_t gl_type)
{
    pthread_mutex_lock(&registry);bool ok=false;
    if(!ready(c) || !name || !surface)goto done;
    struct imported_texture *t=find(c,name);
    if(t && t->dirty && !flush_target(c,t,3u))goto done;
    if(!t)for(unsigned i=0;i<SGFX_UI_TEXTURES;i++)if(!c->group->texture[i].name) {t=&c->group->texture[i];break;}
    if(!t) {failure(c,SGFX_UI_CAPACITY,0);goto done;}
    struct imported_texture replacement={.name=name,.gl_format=gl_format,.gl_type=gl_type,.surface=surface,.inverted=inverted};
    c->surface.retain(surface);
    if(!transfer(c,&replacement,false,true)) {c->surface.release(surface);goto done;}
    if(t->surface)c->surface.release(t->surface);
    *t=replacement;
    if(name<1024u)c->group->tex_slot[name]=(uint16_t)((unsigned)(t-c->group->texture)+1u);
    ok=true;
done:
    pthread_mutex_unlock(&registry);return ok;
}
bool sgfx_ui_context_attach_zerocopy(struct sgfx_ui_context *c,uint32_t name,void *surface,bool inverted,
    uint32_t gl_format,uint32_t gl_type,uint32_t surface_id,
    bool (*bind_fn)(void *,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t),
    bool (*flush_fn)(void *,uint32_t,uint32_t *))
{
    pthread_mutex_lock(&registry);bool ok=false;
    if(!ready(c) || !name || !surface || !surface_id || !bind_fn || !flush_fn || inverted)goto done;
    struct imported_texture *t=find(c,name);
    if(t && t->dirty && !flush_target(c,t,3u))goto done;
    if(!t)for(unsigned i=0;i<SGFX_UI_TEXTURES;i++)if(!c->group->texture[i].name) {t=&c->group->texture[i];break;}
    if(!t)goto done;
    struct sgfx_ui_surface meta={0};uint32_t seed=0;size_t packed=0;
    if(!c->surface.lock(surface,false,&meta,&seed))goto done;
    bool valid=sgfx_ui_surface_valid(&meta,&packed);
    bool unlocked=c->surface.unlock(surface,false,&seed);
    if(!valid || !unlocked || !bind_fn(c->backend.context,name,surface_id,meta.width,meta.height,meta.stride))goto done;
    c->surface.retain(surface);
    if(t->surface)c->surface.release(t->surface);
    *t=(struct imported_texture){.name=name,.seed=seed,.last_used=c->group->frame,
        .gl_format=gl_format,.gl_type=gl_type,.surface=surface,.inverted=false,
        .zero_copy=true,.surface_id=surface_id,.zc_width=meta.width,.zc_height=meta.height,
        .zc_stride=meta.stride,.bind_fn=bind_fn,.flush_fn=flush_fn};
    if(name<1024u)c->group->tex_slot[name]=(uint16_t)((unsigned)(t-c->group->texture)+1u);
    ok=true;
done:
    pthread_mutex_unlock(&registry);return ok;
}
bool sgfx_ui_context_attach(struct sgfx_ui_context *c,uint32_t name,void *surface,bool inverted)
{return sgfx_ui_context_attach_fmt(c,name,surface,inverted,0u,0u);}
bool sgfx_ui_context_refresh(struct sgfx_ui_context *c,uint32_t name)
{
    pthread_mutex_lock(&registry);bool ok=false;
    if(ready(c)) {
        struct imported_texture *t=find(c,name);
        if(!t) {
            ok=true;
        } else {
            t->last_used=c->group->frame;
            if(t->dirty && !t->evicted && t->producer==c) {
                /* Same context rendered into this GPU texture and has not
                 * flushed yet: GPU memory already holds the latest pixels.
                 * Keep t->dirty=true so flush() commits to IOSurface later. */
                c->prof_ref_skip++;
                ok=true;
            } else if(!t->dirty && !t->evicted && c->surface.get_seed &&
                c->surface.get_seed(t->surface)==t->seed) {
                ok=true;
            } else if(t->zero_copy && t->bind_fn) {
                ok=(!t->dirty || flush_target(c,t,2u)) && refresh_zerocopy(c,t);
                if(!ok)ok=(!t->dirty || transfer_ex(c,t,true,false,2u)) && transfer_ex(c,t,false,t->evicted,2u);
            } else {
                ok=(!t->dirty || transfer_ex(c,t,true,false,2u)) && transfer_ex(c,t,false,t->evicted,2u);
            }
        }
    }
    pthread_mutex_unlock(&registry);return ok;
}
bool sgfx_ui_context_dirty(struct sgfx_ui_context *c,uint32_t name)
{
    pthread_mutex_lock(&registry);bool ok=ready(c);
    if(ok) {struct imported_texture *t=find(c,name);if(t) {
        if(t->dirty && t->producer!=c)ok=failure(c,SGFX_UI_BIND,0);
        else {t->dirty=true;t->target=true;t->resident=0;t->producer=c;}
    }}
    pthread_mutex_unlock(&registry);return ok;
}
static void evict_over_budget(struct sgfx_ui_context *c)
{
    if(!c->backend.evict)return;
    size_t resident=0;
    for(unsigned i=0;i<SGFX_UI_TEXTURES;i++)resident+=c->group->texture[i].resident;
    if(resident<=SGFX_UI_TEXTURE_BUDGET)return;
    uint32_t frame=c->group->frame;
    while(resident>SGFX_UI_TEXTURE_KEEP) {
        struct imported_texture *oldest=NULL;
        for(unsigned i=0;i<SGFX_UI_TEXTURES;i++) {
            struct imported_texture *t=&c->group->texture[i];
            if(!t->name || !t->resident || t->dirty || t->target || t->last_used+2u>frame)continue;
            if(!oldest || t->last_used<oldest->last_used)oldest=t;
        }
        if(!oldest)break;
        if(!c->backend.evict(c->backend.context,oldest->name))break;
        resident-=oldest->resident;
        oldest->resident=0;
        oldest->evicted=true;
    }
}
static bool flush(struct sgfx_ui_context *c,bool from_bind)
{
    bool dirty=false;
    for(unsigned i=0;i<SGFX_UI_TEXTURES;i++)if(c->group->texture[i].dirty) {
        dirty=true;if(!flush_target(c,&c->group->texture[i],from_bind?1u:0u))return false;
    }
    if(!dirty && !c->backend.transfer.finish(c->backend.transfer.context))return failure(c,SGFX_UI_TRANSFER,0);
    c->group->frame++;
    evict_over_budget(c);
    return true;
}
bool sgfx_ui_context_flush(struct sgfx_ui_context *c)
{pthread_mutex_lock(&registry);bool ok=ready(c) && flush(c,false);pthread_mutex_unlock(&registry);return ok;}
bool sgfx_ui_context_forget(struct sgfx_ui_context *c,uint32_t name)
{
    pthread_mutex_lock(&registry);bool ok=ready(c);
    if(ok) {struct imported_texture *t=find(c,name);if(t) {
        ok=!t->dirty || flush_target(c,t,3u);
        if(ok) {
            if(name<1024u)c->group->tex_slot[name]=0;
            c->surface.release(t->surface);memset(t,0,sizeof(*t));
        }
    }}
    pthread_mutex_unlock(&registry);return ok;
}
bool sgfx_ui_context_destroy(struct sgfx_ui_context *c)
{
    pthread_mutex_lock(&registry);bool ok=false;
    if(!known(c) || !c->live || (c->owned && !pthread_equal(c->owner,pthread_self())))goto done;
    /* Failed make-current/transfer outcomes retain all backend and surface
     * state for process teardown. They are never retried by deallocation. */
    if(c->report.first_failure || c->group->first_failure)goto done;
    if(c->owned) {
        if(!flush(c,false) || !c->backend.current(c->backend.context,false)) {failure(c,SGFX_UI_BIND,0);goto done;}
        current=NULL;c->owned=false;
    } else {
        for(unsigned i=0;i<SGFX_UI_TEXTURES;i++)if(c->group->texture[i].dirty)goto done;
    }
    if(!group_drop(c->group))goto done;
    c->backend.destroy(c->backend.context);c->live=c->report.live=false;c->object=NULL;ok=true;
done:
    pthread_mutex_unlock(&registry);return ok;
}
