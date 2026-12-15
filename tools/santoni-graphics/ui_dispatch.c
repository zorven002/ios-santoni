/* GLI calls use the exact retained20H392 slot/signature metadata. Resource
 * import is CPU staging; this code never exposes IOSurface memory for DMA. */
#include "ui_dispatch.h"
#include "ui_backend.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
bool sgfx_ui_bind(void *context)
{return context && sgfx_ui_context_bind(context);}
void sgfx_ui_unsupported(void *context,unsigned slot)
{sgfx_ui_context_fail(context,SGFX_UI_UNSUPPORTED,slot);}
void sgfx_ui_trace_slot(unsigned slot,const char *name)
{
    static uint64_t seen[17];
    static unsigned printed;
    if(slot>=1036u || printed>=120u)return;
    uint64_t mask=1ull<<(slot&63u);
    if(seen[slot>>6]&mask)return;
    seen[slot>>6]|=mask;
    printed++;
    fprintf(stderr,"UGG GL[%u]: slot=%u %s\n",printed,slot,name);
    (void)fflush(stderr);
}
_Noreturn void sgfx_ui_invalid(void *context)
{sgfx_ui_unsupported(context,UINT32_MAX);abort();}
void sgfx_ui_noop(void *context) {(void)context;}
static bool handle(void *context,GLhandleARB value,GLuint *out)
{
    if(!sgfx_ui_bind(context))return false;
    uintptr_t v=(uintptr_t)value;
    if(v>UINT32_MAX) {sgfx_ui_unsupported(context,UINT32_MAX);return false;}
    *out=(GLuint)v;return true;
}
static int unit(void *context)
{
    GLint active=0;glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
    if(active<(GLint)GL_TEXTURE0 || (unsigned)(active-GL_TEXTURE0)>=SGFX_UI_UNITS) {
        sgfx_ui_unsupported(context,342);return -1;
    }
    return active-(GLint)GL_TEXTURE0;
}
GLenum sgfx_ui_target(void *context,GLenum target)
{
    if(target!=GL_TEXTURE_2D && target!=GL_TEXTURE_RECTANGLE)return target;
    struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);int u=unit(context);
    if(!m || u<0)return GL_TEXTURE_2D;
    glBindTexture(GL_TEXTURE_2D,target==GL_TEXTURE_RECTANGLE?m->texture_rect[u]:m->texture_2d[u]);
    return GL_TEXTURE_2D;
}
void sgfx_ui_DeleteObjectARB(void *context,GLhandleARB object)
{
    GLuint name;if(!handle(context,object,&name))return;
    if(glIsProgram(name))glDeleteProgram(name);else glDeleteShader(name);
}
void sgfx_ui_GetObjectParameterivARB(void *context,GLhandleARB object,GLenum pname,GLint *out)
{
    GLuint name;if(!out || !handle(context,object,&name))return;
    bool program=glIsProgram(name);
    if(pname==GL_OBJECT_TYPE_ARB)*out=program?GL_PROGRAM_OBJECT_ARB:GL_SHADER_OBJECT_ARB;
    else if(program)glGetProgramiv(name,pname,out);
    else glGetShaderiv(name,pname==GL_OBJECT_SUBTYPE_ARB?GL_SHADER_TYPE:pname,out);
}
void sgfx_ui_GetInfoLogARB(void *context,GLhandleARB object,GLsizei size,GLsizei *length,GLcharARB *out)
{
    GLuint name;if(!handle(context,object,&name))return;
    if(glIsProgram(name))glGetProgramInfoLog(name,size,length,out);else glGetShaderInfoLog(name,size,length,out);
}
void sgfx_ui_GetAttachedObjectsARB(void *context,GLhandleARB object,GLsizei max,GLsizei *count,GLhandleARB *out)
{
    GLuint name;if(!handle(context,object,&name))return;
    if(max<0 || (max && !out) || (unsigned)max>64) {sgfx_ui_unsupported(context,631);return;}
    GLuint names[64];GLsizei n=0;glGetAttachedShaders(name,max,&n,names);
    if(n<0 || n>max) {sgfx_ui_unsupported(context,631);return;}
    for(GLsizei i=0;i<n;i++)out[i]=(GLhandleARB)(uintptr_t)names[i];
    if(count)*count=n;
}
GLhandleARB sgfx_ui_GetHandleARB(void *context,GLenum pname)
{
    if(!sgfx_ui_bind(context))return (GLhandleARB)0;
    if(pname!=GL_PROGRAM_OBJECT_ARB) {sgfx_ui_unsupported(context,601);return (GLhandleARB)0;}
    GLint name=0;glGetIntegerv(GL_CURRENT_PROGRAM,&name);return (GLhandleARB)(uintptr_t)(GLuint)name;
}
void sgfx_ui_Flush(void *context)
{
    static unsigned fl_seen;
    if(++fl_seen<=6) {fprintf(stderr,"UGG EAGL: Flush #%u\n",fl_seen);(void)fflush(stderr);}
    if(sgfx_ui_bind(context)) {
        struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);
        if(m)m->last_dirty_tex=0;
        sgfx_ui_context_flush(context);
    }
}
void sgfx_ui_Finish(void *context) {sgfx_ui_Flush(context);}
void sgfx_ui_FinishObjectAPPLE(void *context,GLenum object,GLint name)
{(void)object;(void)name;sgfx_ui_Flush(context);}
GLboolean sgfx_ui_TestObjectAPPLE(void *context,GLenum object,GLuint name)
{
    (void)object;(void)name;
    if(!sgfx_ui_bind(context))return GL_FALSE;
    struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);
    if(m)m->last_dirty_tex=0;
    return sgfx_ui_context_flush(context)?GL_TRUE:GL_FALSE;
}
void sgfx_ui_BindTexture(void *context,GLenum target,GLuint name)
{
    sgfx_ui_trace_slot(5,"glBindTexture");
    if(!sgfx_ui_bind(context))return;
    struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);
    bool first_rect=false;
    if(target==GL_TEXTURE_2D || target==GL_TEXTURE_RECTANGLE) {
        int u=unit(context);if(!m || u<0)return;
        uint64_t bit=1ull<<(unsigned)u;
        if(target==GL_TEXTURE_RECTANGLE) {
            m->texture_rect[u]=name;
            if(name)m->rect_units_mask|=bit; else m->rect_units_mask&=~bit;
            if(name && name<4096u && !(m->rect_init[name>>6]&(1ull<<(name&63u)))) {
                m->rect_init[name>>6]|=1ull<<(name&63u);
                first_rect=true;
            }
        } else {
            m->texture_2d[u]=name;
            if(name)m->tex_units_mask|=bit; else m->tex_units_mask&=~bit;
        }
        target=GL_TEXTURE_2D;
    }
    glBindTexture(target,name);
    if(first_rect) {
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    }
}
void sgfx_ui_DeleteTextures(void *context,GLsizei count,const GLuint *names)
{
    if(!sgfx_ui_bind(context))return;
    if(count<0 || (count && !names)) {sgfx_ui_unsupported(context,59);return;}
    struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);if(!m)return;
    for(GLsizei i=0;i<count;i++) {
        if(!sgfx_ui_context_forget(context,names[i]))return;
        if(names[i] && names[i]<4096u)m->rect_init[names[i]>>6]&=~(1ull<<(names[i]&63u));
        if(m->last_dirty_tex==names[i])m->last_dirty_tex=0;
        for(unsigned k=0;k<64u;k++)
            if(m->fbo_map[k].fbo && m->fbo_map[k].is_tex && m->fbo_map[k].color_tex==names[i]) {
                m->fbo_map[k].color_tex=0;m->fbo_map[k].is_tex=false;
            }
        for(unsigned u=0;u<SGFX_UI_UNITS;u++) {
            uint64_t bit=1ull<<u;
            if(m->texture_2d[u]==names[i]) {m->texture_2d[u]=0;m->tex_units_mask&=~bit;}
            if(m->texture_rect[u]==names[i]) {m->texture_rect[u]=0;m->rect_units_mask&=~bit;}
        }
    }
    glDeleteTextures(count,names);
}
struct tex_fmt_seen {unsigned op;GLint oi,ni;GLenum of,ot,nf,nt;};
static void log_tex_fmt(unsigned op,GLenum tgt,GLint oi,GLenum of,GLenum ot,
    GLint ni,GLenum nf,GLenum nt,GLsizei w,GLsizei h)
{
    static struct tex_fmt_seen seen[24];
    static unsigned count;
    for(unsigned i=0;i<count;i++) {
        if(seen[i].op==op && seen[i].oi==oi && seen[i].of==of && seen[i].ot==ot)return;
    }
    if(count<24u) {
        seen[count++]=(struct tex_fmt_seen){op,oi,ni,of,ot,nf,nt};
        fprintf(stderr,"UGG GL TEXFMT #%u op=%u tgt=0x%x int=0x%x->0x%x fmt=0x%x->0x%x type=0x%x->0x%x %dx%d\n",
            count,op,(unsigned)tgt,(unsigned)oi,(unsigned)ni,(unsigned)of,(unsigned)nf,(unsigned)ot,(unsigned)nt,(int)w,(int)h);
        (void)fflush(stderr);
    }
}
static void normalize_tex_fmt(void *context,bool storage,GLint *internal,GLenum *format,GLenum *type)
{
    unsigned api=sgfx_ui_context_api(context);
    if(type) {
        if(*type==0x8367u) *type=GL_UNSIGNED_BYTE;
        else if(api>=3u && *type==0x8d61u) *type=0x140bu;
        else if(api<3u && *type==0x140bu) *type=0x8d61u;
    }
    if(format && *format==0x93a1u) *format=GL_BGRA;
    if(!internal)return;
    if(storage) {
        if(*internal==GL_BGRA) *internal=0x93a1;
        else if(*internal==GL_RGBA) *internal=GL_RGBA8;
        else if(*internal==GL_RGB) *internal=GL_RGB8;
        else if(*internal==0x8c42) *internal=0x8c43;
        return;
    }
    if(*internal==0x803c) *internal=GL_ALPHA;
    else if(*internal==0x8040) *internal=GL_LUMINANCE;
    else if(*internal==0x8045) *internal=GL_LUMINANCE_ALPHA;
    else if(*internal==0x8c40) *internal=GL_RGB;
    else if(*internal==0x93a1) *internal=(format && *format==GL_BGRA)?GL_BGRA:GL_RGBA8;
    if(format && *format==GL_BGRA) {
        if(*internal==GL_RGBA || *internal==GL_RGBA8 || *internal==0x8c42 || *internal==0x8c43)
            *internal=GL_BGRA;
    } else if(api<3u) {
        if(*internal==GL_RGBA8 || *internal==0x8c42 || *internal==0x8c43) *internal=GL_RGBA;
        else if(*internal==GL_RGB8) *internal=GL_RGB;
    }
}
void sgfx_ui_TexImage2D(void *context,GLenum target,GLint level,GLint internal,
    GLsizei width,GLsizei height,GLint border,GLenum format,GLenum type,const void *pixels)
{
    if(!sgfx_ui_bind(context))return;target=sgfx_ui_target(context,target);
    GLint texture=0;glGetIntegerv(GL_TEXTURE_BINDING_2D,&texture);
    if((target==GL_TEXTURE_2D && !sgfx_ui_context_forget(context,(GLuint)texture)))return;
    GLint oi=internal;GLenum of=format,ot=type;
    normalize_tex_fmt(context,false,&internal,&format,&type);
    log_tex_fmt(1u,target,oi,of,ot,internal,format,type,width,height);
    glTexImage2D(target,level,internal,width,height,border,format,type,pixels);
}
void sgfx_ui_TexSubImage2D(void *context,GLenum target,GLint level,GLint x,GLint y,
    GLsizei width,GLsizei height,GLenum format,GLenum type,const void *pixels)
{
    if(!sgfx_ui_bind(context))return;target=sgfx_ui_target(context,target);
    GLenum of=format,ot=type;
    normalize_tex_fmt(context,false,NULL,&format,&type);
    log_tex_fmt(2u,target,0,of,ot,0,format,type,width,height);
    glTexSubImage2D(target,level,x,y,width,height,format,type,pixels);
}
void sgfx_ui_TexStorage2D(void *context,GLenum target,GLsizei levels,GLenum internalformat,GLsizei width,GLsizei height)
{
    sgfx_ui_trace_slot(1031,"glTexStorage2D");
    if(!sgfx_ui_bind(context))return;target=sgfx_ui_target(context,target);
    GLint texture=0;glGetIntegerv(GL_TEXTURE_BINDING_2D,&texture);
    if((target==GL_TEXTURE_2D && !sgfx_ui_context_forget(context,(GLuint)texture)))return;
    GLint ni=(GLint)internalformat;
    normalize_tex_fmt(context,true,&ni,NULL,NULL);
    log_tex_fmt(3u,target,(GLint)internalformat,0u,0u,ni,0u,0u,width,height);
    glTexStorage2D(target,levels,(GLenum)ni,width,height);
}
void sgfx_ui_CompressedTexImage2D(void *context,GLenum target,GLint level,GLenum internalformat,
    GLsizei width,GLsizei height,GLint border,GLsizei imageSize,const void *data)
{
    if(!sgfx_ui_bind(context))return;target=sgfx_ui_target(context,target);
    GLint texture=0;glGetIntegerv(GL_TEXTURE_BINDING_2D,&texture);
    if(target==GL_TEXTURE_2D && !sgfx_ui_context_forget(context,(GLuint)texture))return;
    glCompressedTexImage2D(target,level,internalformat,width,height,border,imageSize,data);
}
void sgfx_ui_CompressedTexSubImage2D(void *context,GLenum target,GLint level,GLint xoffset,GLint yoffset,
    GLsizei width,GLsizei height,GLenum format,GLsizei imageSize,const void *data)
{
    if(!sgfx_ui_bind(context))return;
    glCompressedTexSubImage2D(sgfx_ui_target(context,target),level,xoffset,yoffset,width,height,format,imageSize,data);
}
void sgfx_ui_CopyTexImage2D(void *context,GLenum target,GLint level,GLenum internalformat,
    GLint x,GLint y,GLsizei width,GLsizei height,GLint border)
{
    if(!sgfx_ui_bind(context))return;target=sgfx_ui_target(context,target);
    GLint texture=0;glGetIntegerv(GL_TEXTURE_BINDING_2D,&texture);
    if(target==GL_TEXTURE_2D && !sgfx_ui_context_forget(context,(GLuint)texture))return;
    GLint ni=(GLint)internalformat;
    normalize_tex_fmt(context,false,&ni,NULL,NULL);
    glCopyTexImage2D(target,level,(GLenum)ni,x,y,width,height,border);
}
void sgfx_ui_CopyTexSubImage2D(void *context,GLenum target,GLint level,GLint xoffset,GLint yoffset,
    GLint x,GLint y,GLsizei width,GLsizei height)
{
    if(!sgfx_ui_bind(context))return;
    glCopyTexSubImage2D(sgfx_ui_target(context,target),level,xoffset,yoffset,x,y,width,height);
}
void sgfx_ui_GenerateMipmapEXT(void *context,GLenum target)
{
    if(!sgfx_ui_bind(context))return;
    glGenerateMipmap(sgfx_ui_target(context,target));
}
void sgfx_ui_TexParameteri(void *context,GLenum target,GLenum pname,GLint value)
{if(sgfx_ui_bind(context))glTexParameteri(sgfx_ui_target(context,target),pname,value);}
void sgfx_ui_TexParameterf(void *context,GLenum target,GLenum pname,GLfloat value)
{if(sgfx_ui_bind(context))glTexParameterf(sgfx_ui_target(context,target),pname,value);}
void sgfx_ui_TexParameterfv(void *context,GLenum target,GLenum pname,const GLfloat *values)
{if(sgfx_ui_bind(context))glTexParameterfv(sgfx_ui_target(context,target),pname,values);}
void sgfx_ui_TexParameteriv(void *context,GLenum target,GLenum pname,const GLint *values)
{if(sgfx_ui_bind(context))glTexParameteriv(sgfx_ui_target(context,target),pname,values);}
void sgfx_ui_GetTexParameterfv(void *context,GLenum target,GLenum pname,GLfloat *values)
{if(sgfx_ui_bind(context))glGetTexParameterfv(sgfx_ui_target(context,target),pname,values);}
void sgfx_ui_GetTexParameteriv(void *context,GLenum target,GLenum pname,GLint *values)
{if(sgfx_ui_bind(context))glGetTexParameteriv(sgfx_ui_target(context,target),pname,values);}
void sgfx_ui_GetTexLevelParameteriv(void *context,GLenum target,GLint level,GLenum pname,GLint *values)
{if(sgfx_ui_bind(context))glGetTexLevelParameteriv(sgfx_ui_target(context,target),level,pname,values);}
void sgfx_ui_FramebufferTexture2DEXT(void *context,GLenum target,GLenum attachment,GLenum textarget,GLuint texture,GLint level)
{
    sgfx_ui_trace_slot(677,"glFramebufferTexture2DEXT");
    if(!sgfx_ui_bind(context))return;
    static unsigned fbo_seen;
    if(++fbo_seen<=6) {
        fprintf(stderr,"UGG EAGL: FboTex2D #%u tgt=0x%x att=0x%x textgt=0x%x tex=%u\n",fbo_seen,target,attachment,textarget,texture);
        (void)fflush(stderr);
    }
    if(textarget==GL_TEXTURE_RECTANGLE)textarget=GL_TEXTURE_2D;
    glFramebufferTexture2D(target,attachment,textarget,texture,level);
    struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);
    if(m && (target==GL_FRAMEBUFFER || target==0x8ca9u) && attachment==GL_COLOR_ATTACHMENT0 && m->fbo_tracked && m->bound_fbo) {
        m->last_dirty_tex=0;
        unsigned slot=64u;
        for(unsigned k=0;k<64u;k++)if(m->fbo_map[k].fbo==m->bound_fbo) {slot=k;break;}
        if(slot==64u)for(unsigned k=0;k<64u;k++)if(!m->fbo_map[k].fbo) {slot=k;break;}
        if(slot<64u) {
            m->fbo_map[slot].fbo=m->bound_fbo;
            m->fbo_map[slot].color_tex=texture;
            m->fbo_map[slot].is_tex=(texture!=0);
        }
    }
}
void sgfx_ui_BindFramebufferEXT(void *context,GLenum target,GLuint name)
{
    sgfx_ui_trace_slot(672,"glBindFramebufferEXT");
    if(!sgfx_ui_bind(context))return;
    glBindFramebuffer(target,name);
    struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);
    if(m && (target==GL_FRAMEBUFFER || target==0x8ca9u)) {
        if(!m->fbo_tracked || m->bound_fbo!=name)m->last_dirty_tex=0;
        m->bound_fbo=name;
        m->fbo_tracked=true;
    }
}
void sgfx_ui_DeleteFramebuffersEXT(void *context,GLsizei count,const GLuint *names)
{
    if(!sgfx_ui_bind(context))return;
    struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);
    if(m && count>0 && names) {
        for(GLsizei i=0;i<count;i++) {
            if(m->bound_fbo==names[i]) {m->bound_fbo=0;m->last_dirty_tex=0;}
            for(unsigned k=0;k<64u;k++)if(m->fbo_map[k].fbo==names[i]) {
                m->fbo_map[k].fbo=0;m->fbo_map[k].color_tex=0;m->fbo_map[k].is_tex=false;
            }
        }
    }
    glDeleteFramebuffers(count,names);
}
void sgfx_ui_ShaderSourceARB(void *context,GLhandleARB object,GLsizei count,const GLcharARB **text,const GLint *length)
{
    sgfx_ui_trace_slot(595,"glShaderSourceARB");
    GLuint name;if(!handle(context,object,&name))return;
    if(count<0 || count>64 || (count && !text)) {sgfx_ui_unsupported(context,595);return;}
    struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);if(!m)return;
    char samplers[SGFX_UI_RECT_SAMPLERS][SGFX_UI_SHADER_NAME];unsigned n_rect=0;
    char *source=sgfx_ui_shader_source_multi(count,(const char *const *)text,length,samplers,&n_rect);
    if(!source) {
        static unsigned bad_seen;
        if(++bad_seen<=4) {
            fprintf(stderr,"UGG GL SHADER BAD #%u cnt=%d head0=%.120s head1=%.120s\n",
                bad_seen,count,(count>0 && text[0])?text[0]:"",(count>1 && text[1])?text[1]:"");
            (void)fflush(stderr);
        }
        sgfx_ui_unsupported(context,595);return;
    }
    sgfx_ui_mesa_meta_lock(m);struct sgfx_ui_shader_record *shaders=sgfx_ui_mesa_shaders(m);
    unsigned index=SGFX_UI_SHADERS;
    for(unsigned i=0;i<SGFX_UI_SHADERS;i++)if(shaders[i].name==name) {index=i;break;}
    if(index==SGFX_UI_SHADERS)for(unsigned i=0;i<SGFX_UI_SHADERS;i++)if(!shaders[i].name || !glIsShader(shaders[i].name)) {index=i;break;}
    if(index==SGFX_UI_SHADERS) {sgfx_ui_mesa_meta_unlock(m);free(source);sgfx_ui_unsupported(context,595);return;}
    static unsigned sh_seen;
    if(++sh_seen<=6) {
        fprintf(stderr,"UGG GL SHADER #%u shader=%u n_rect=%u rect0='%s' head=%.160s\n",
            sh_seen,name,n_rect,n_rect?samplers[0]:"",source);
        (void)fflush(stderr);
    }
    const GLchar *part=source;glShaderSource(name,1,&part,NULL);free(source);
    shaders[index].name=name;shaders[index].rect_count=n_rect;
    memcpy(shaders[index].sampler,n_rect?samplers[0]:"",sizeof(shaders[index].sampler));
    memcpy(shaders[index].rect_samplers,samplers,sizeof(samplers));
    sgfx_ui_mesa_meta_unlock(m);
}
void sgfx_ui_LinkProgramARB(void *context,GLhandleARB object)
{
    sgfx_ui_trace_slot(599,"glLinkProgramARB");
    GLuint name;if(!handle(context,object,&name))return;
    struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);if(!m)return;
    sgfx_ui_mesa_meta_lock(m);
    struct sgfx_ui_shader_record *shaders=sgfx_ui_mesa_shaders(m);
    struct sgfx_ui_program_record *programs=sgfx_ui_mesa_programs(m);
    glLinkProgram(name);
    GLint linked=0;glGetProgramiv(name,GL_LINK_STATUS,&linked);
    if(!linked) {
        static unsigned link_fail;
        if(++link_fail<=6) {
            char logbuf[256]={0};GLsizei llen=0;
            glGetProgramInfoLog(name,(GLsizei)sizeof(logbuf)-1,&llen,logbuf);
            fprintf(stderr,"UGG EAGL: LinkProgram FAIL #%u prog=%u: %.200s\n",link_fail,name,logbuf);
            (void)fflush(stderr);
        }
        sgfx_ui_mesa_meta_unlock(m);return;
    }
    GLuint attached[64];GLsizei count=0;glGetAttachedShaders(name,64,&count,attached);
    if(count<0 || count>64) {sgfx_ui_mesa_meta_unlock(m);sgfx_ui_unsupported(context,597);return;}
    char unique[SGFX_UI_RECT_SAMPLERS][SGFX_UI_SHADER_NAME];unsigned n_rect=0;
    for(GLsizei i=0;i<count;i++) {
        for(unsigned s=0;s<SGFX_UI_SHADERS;s++) {
            if(shaders[s].name!=attached[i])continue;
            unsigned sc=shaders[s].rect_count;
            if(!sc && shaders[s].sampler[0])sc=1;
            for(unsigned k=0;k<sc;k++) {
                const char *sname=(k==0 && !shaders[s].rect_count)?shaders[s].sampler:shaders[s].rect_samplers[k];
                if(!sname[0])continue;
                unsigned f=0;while(f<n_rect && strcmp(unique[f],sname))f++;
                if(f==n_rect) {
                    if(n_rect>=SGFX_UI_RECT_SAMPLERS) {sgfx_ui_mesa_meta_unlock(m);sgfx_ui_unsupported(context,597);return;}
                    memcpy(unique[n_rect++],sname,SGFX_UI_SHADER_NAME);
                }
            }
        }
    }
    unsigned index=SGFX_UI_SHADERS;
    for(unsigned i=0;i<SGFX_UI_SHADERS;i++)if(programs[i].name==name) {index=i;break;}
    if(index==SGFX_UI_SHADERS)for(unsigned i=0;i<SGFX_UI_SHADERS;i++)if(!programs[i].name || !glIsProgram(programs[i].name)) {index=i;break;}
    if(index==SGFX_UI_SHADERS) {sgfx_ui_mesa_meta_unlock(m);sgfx_ui_unsupported(context,597);return;}
    programs[index].name=name;programs[index].scale=programs[index].sampler=-1;programs[index].rect_count=n_rect;
    for(unsigned k=0;k<SGFX_UI_RECT_SAMPLERS;k++)programs[index].scales[k]=programs[index].samplers[k]=-1;
    for(unsigned k=0;k<n_rect;k++) {
        char uname[SGFX_UI_SHADER_NAME+24];
        if(k==0)snprintf(uname,sizeof(uname),"sgfx_rect_scale");
        else snprintf(uname,sizeof(uname),"sgfx_rect_scale_%s",unique[k]);
        programs[index].scales[k]=glGetUniformLocation(name,uname);
        programs[index].samplers[k]=glGetUniformLocation(name,unique[k]);
    }
    if(n_rect>0) {
        programs[index].scale=programs[index].scales[0];
        programs[index].sampler=programs[index].samplers[0];
        if(m->group)__atomic_store_n(&m->group->any_rect_program,true,__ATOMIC_RELEASE);
        else m->any_rect_program=true;
    }
    if(m->group) {
        if(!__atomic_add_fetch(&m->group->meta_gen,1u,__ATOMIC_RELEASE))
            __atomic_store_n(&m->group->meta_gen,1u,__ATOMIC_RELEASE);
    } else if(!++m->meta_gen)m->meta_gen=1u;
    m->last_prog_gen=0;
    sgfx_ui_mesa_meta_unlock(m);
}
static bool before_draw(void *context)
{
    if(!sgfx_ui_bind(context))return false;
    struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);if(!m)return false;
    bool has_rect=m->group?__atomic_load_n(&m->group->any_rect_program,__ATOMIC_ACQUIRE):m->any_rect_program;
    if(!has_rect && !m->rect_units_mask) {
        uint64_t mask=m->tex_units_mask;
        while(mask) {
            unsigned u=(unsigned)__builtin_ctzll(mask);
            mask&=mask-1ull;
            uint32_t tex=m->texture_2d[u];
            if(tex) {
                if(tex==m->last_dirty_tex)m->last_dirty_tex=0;
                if(!sgfx_ui_context_refresh(context,tex))return false;
            }
        }
        return true;
    }
    GLint program=0;
    glGetIntegerv(GL_CURRENT_PROGRAM,&program);
    unsigned rect_count=0;GLint scales[SGFX_UI_RECT_SAMPLERS],samplers[SGFX_UI_RECT_SAMPLERS];
    uint32_t cur_gen=m->group?__atomic_load_n(&m->group->meta_gen,__ATOMIC_ACQUIRE):m->meta_gen;
    if(program>0 && (uint32_t)program==m->last_prog_name && cur_gen!=0u && m->last_prog_gen==cur_gen) {
        rect_count=m->last_prog_rect_count;
        for(unsigned k=0;k<rect_count && k<SGFX_UI_RECT_SAMPLERS;k++) {
            scales[k]=m->last_prog_scales[k];samplers[k]=m->last_prog_samplers[k];
        }
    } else if(program>0) {
        sgfx_ui_mesa_meta_lock(m);struct sgfx_ui_program_record *programs=sgfx_ui_mesa_programs(m);
        cur_gen=m->group?m->group->meta_gen:m->meta_gen;
        for(unsigned i=0;i<SGFX_UI_SHADERS;i++) {
            if(programs[i].name==(uint32_t)program) {
                rect_count=programs[i].rect_count;
                if(!rect_count && programs[i].scale>=0) {
                    rect_count=1;scales[0]=programs[i].scale;samplers[0]=programs[i].sampler;
                } else {
                    for(unsigned k=0;k<rect_count && k<SGFX_UI_RECT_SAMPLERS;k++) {
                        scales[k]=programs[i].scales[k];samplers[k]=programs[i].samplers[k];
                    }
                }
                break;
            }
        }
        sgfx_ui_mesa_meta_unlock(m);
        if(cur_gen!=0u) {
            m->last_prog_name=(uint32_t)program;
            m->last_prog_gen=cur_gen;
            m->last_prog_rect_count=rect_count;
            for(unsigned k=0;k<rect_count && k<SGFX_UI_RECT_SAMPLERS;k++) {
                m->last_prog_scales[k]=scales[k];m->last_prog_samplers[k]=samplers[k];
            }
        } else {
            m->last_prog_name=0;
            m->last_prog_gen=0;
        }
    }
    if(!rect_count && !m->rect_units_mask) {
        uint64_t mask=m->tex_units_mask;
        while(mask) {
            unsigned u=(unsigned)__builtin_ctzll(mask);
            mask&=mask-1ull;
            uint32_t tex=m->texture_2d[u];
            if(tex) {
                if(tex==m->last_dirty_tex)m->last_dirty_tex=0;
                if(!sgfx_ui_context_refresh(context,tex))return false;
            }
        }
        return true;
    }
    GLint active=0;
    glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
    GLint rect_units[SGFX_UI_RECT_SAMPLERS];
    uint64_t rect_unit_mask=0;
    for(unsigned k=0;k<rect_count;k++) {
        rect_units[k]=-1;
        if(scales[k]<0)continue;
        if(samplers[k]<0) {sgfx_ui_unsupported(context,65);return false;}
        glGetUniformiv((GLuint)program,samplers[k],&rect_units[k]);
        if(rect_units[k]<0 || (unsigned)rect_units[k]>=SGFX_UI_UNITS) {sgfx_ui_unsupported(context,65);return false;}
        rect_unit_mask|=1ull<<(unsigned)rect_units[k];
    }
    uint64_t umask=m->tex_units_mask|m->rect_units_mask|rect_unit_mask;
    bool changed_active=false;
    while(umask) {
        unsigned u=(unsigned)__builtin_ctzll(umask);
        umask&=umask-1ull;
        if(m->texture_2d[u]) {
            if(m->texture_2d[u]==m->last_dirty_tex)m->last_dirty_tex=0;
            if(!sgfx_ui_context_refresh(context,m->texture_2d[u])) {
                if(changed_active)glActiveTexture((GLenum)active);
                return false;
            }
        }
        if(m->texture_rect[u]) {
            if(m->texture_rect[u]==m->last_dirty_tex)m->last_dirty_tex=0;
            if(!sgfx_ui_context_refresh(context,m->texture_rect[u])) {
                if(changed_active)glActiveTexture((GLenum)active);
                return false;
            }
        }
        GLint matched_scale=-1;
        for(unsigned k=0;k<rect_count;k++)if(rect_units[k]==(GLint)u && scales[k]>=0) {matched_scale=scales[k];break;}
        uint32_t bound_tex=(matched_scale>=0 && m->texture_rect[u])?m->texture_rect[u]:m->texture_2d[u];
        glActiveTexture(GL_TEXTURE0+u);changed_active=true;
        glBindTexture(GL_TEXTURE_2D,bound_tex);
        for(unsigned k=0;k<rect_count;k++) {
            if(rect_units[k]!=(GLint)u || scales[k]<0)continue;
            GLint width=0,height=0;
            if(bound_tex) {
                glGetTexLevelParameteriv(GL_TEXTURE_2D,0,GL_TEXTURE_WIDTH,&width);
                glGetTexLevelParameteriv(GL_TEXTURE_2D,0,GL_TEXTURE_HEIGHT,&height);
            }
            if(width<=0 || height<=0) {
                glUniform2f(scales[k],1.0f,1.0f);
                continue;
            }
            glUniform2f(scales[k],1.0f/(GLfloat)width,1.0f/(GLfloat)height);
        }
    }
    if(changed_active)glActiveTexture((GLenum)active);
    return true;
}
static void after_draw(void *context)
{
    struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);
    if(m && m->fbo_tracked) {
        uint32_t fbo=m->bound_fbo;
        if(!fbo)return;
        for(unsigned k=0;k<64u;k++) {
            if(m->fbo_map[k].fbo==fbo) {
                if(!m->fbo_map[k].is_tex || !m->fbo_map[k].color_tex)return;
                uint32_t tex=m->fbo_map[k].color_tex;
                if(tex==m->last_dirty_tex)return;
                if(sgfx_ui_context_dirty(context,tex))m->last_dirty_tex=tex;
                return;
            }
        }
    }
    GLint fbo=0,type=0,name=0;glGetIntegerv(GL_FRAMEBUFFER_BINDING,&fbo);
    if(fbo) {
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,&type);
        if(type==GL_TEXTURE || type==GL_RENDERBUFFER)
            glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,&name);
    }
    static unsigned draw_seen;
    if(++draw_seen<=8) {
        fprintf(stderr,"UGG EAGL: after_draw #%u fbo=%d type=0x%x name=%d\n",draw_seen,(int)fbo,(unsigned)type,(int)name);
        (void)fflush(stderr);
    }
    if(!fbo || type!=GL_TEXTURE)return;
    if(name>0)sgfx_ui_context_dirty(context,(GLuint)name);
}
void sgfx_ui_DrawArrays(void *context,GLenum mode,GLint first,GLsizei count)
{if(before_draw(context)) {glDrawArrays(mode,first,count);after_draw(context);}}
void sgfx_ui_DrawElements(void *context,GLenum mode,GLsizei count,GLenum type,const void *indices)
{if(before_draw(context)) {glDrawElements(mode,count,type,indices);after_draw(context);}}
void sgfx_ui_DrawArraysInstanced(void *context,GLenum mode,GLint first,GLsizei count,GLsizei instances)
{if(before_draw(context)) {glDrawArraysInstanced(mode,first,count,instances);after_draw(context);}}
void sgfx_ui_DrawElementsInstanced(void *context,GLenum mode,GLsizei count,GLenum type,const void *indices,GLsizei instances)
{if(before_draw(context)) {glDrawElementsInstanced(mode,count,type,indices,instances);after_draw(context);}}
void sgfx_ui_Clear(void *context,GLbitfield mask)
{if(sgfx_ui_bind(context)) {glClear(mask);after_draw(context);}}
void sgfx_ui_ClearBufferiv(void *context,GLenum buffer,GLint draw,const GLint *value)
{if(sgfx_ui_bind(context)) {glClearBufferiv(buffer,draw,value);after_draw(context);}}
void sgfx_ui_ClearBufferuiv(void *context,GLenum buffer,GLint draw,const GLuint *value)
{if(sgfx_ui_bind(context)) {glClearBufferuiv(buffer,draw,value);after_draw(context);}}
void sgfx_ui_ClearBufferfv(void *context,GLenum buffer,GLint draw,const GLfloat *value)
{if(sgfx_ui_bind(context)) {glClearBufferfv(buffer,draw,value);after_draw(context);}}
void sgfx_ui_ClearBufferfi(void *context,GLenum buffer,GLint draw,GLfloat depth,GLint stencil)
{if(sgfx_ui_bind(context)) {glClearBufferfi(buffer,draw,depth,stencil);after_draw(context);}}
void sgfx_ui_DrawRangeElements(void *context,GLenum mode,GLuint start,GLuint end,GLsizei count,GLenum type,const void *indices)
{if(before_draw(context)) {glDrawRangeElements(mode,start,end,count,type,indices);after_draw(context);}}
void sgfx_ui_BlitFramebufferEXT(void *context,GLint srcX0,GLint srcY0,GLint srcX1,GLint srcY1,
    GLint dstX0,GLint dstY0,GLint dstX1,GLint dstY1,GLbitfield mask,GLenum filter)
{
    sgfx_ui_trace_slot(755,"glBlitFramebufferEXT");
    if(!sgfx_ui_bind(context))return;
    if(sgfx_ui_context_api(context)>=3u) {
        GLint rfbo=0,rtype=0,rname=0;
        glGetIntegerv(0x8caau/*GL_READ_FRAMEBUFFER_BINDING*/,&rfbo);
        if(rfbo) {
            glGetFramebufferAttachmentParameteriv(0x8ca8u/*GL_READ_FRAMEBUFFER*/,GL_COLOR_ATTACHMENT0,
                GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,&rtype);
            if(rtype==GL_TEXTURE) {
                glGetFramebufferAttachmentParameteriv(0x8ca8u,GL_COLOR_ATTACHMENT0,
                    GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,&rname);
                if(rname>0 && !sgfx_ui_context_refresh(context,(GLuint)rname))return;
            }
        }
    }
    glBlitFramebuffer(srcX0,srcY0,srcX1,srcY1,dstX0,dstY0,dstX1,dstY1,mask,filter);
    after_draw(context);
}
const GLubyte *sgfx_ui_GetString(void *context,GLenum name)
{
    if(!sgfx_ui_bind(context))return NULL;
    /* Retained20H392 recognizes0x8a1e as its separate private extension list.
     * Santoni implements none of those private extensions. Do not ask Mesa
     * to interpret this enum or consume the caller's existing GL error. */
    if(name==0x8a1e)return (const GLubyte *)"";
    return glGetString(name);
}
GLenum sgfx_ui_GetError(void *context)
{
    sgfx_ui_trace_slot(102,"glGetError");
    if(!sgfx_ui_bind(context))return GL_INVALID_OPERATION;
    GLenum err=glGetError();
    if(err!=GL_NO_ERROR) {
        static unsigned err_seen;
        if(++err_seen<=12) {fprintf(stderr,"UGG EAGL: glGetError #%u -> 0x%x\n",err_seen,(unsigned)err);(void)fflush(stderr);}
    }
    return err;
}
void sgfx_ui_GetIntegerv(void *context,GLenum pname,GLint *out)
{
    sgfx_ui_trace_slot(104,"glGetIntegerv");
    if(!out || !sgfx_ui_bind(context))return;
    if(pname==GL_TEXTURE_BINDING_2D || pname==GL_TEXTURE_BINDING_RECTANGLE) {
        struct sgfx_ui_mesa *m=sgfx_ui_context_backend(context);int u=unit(context);if(!m || u<0)return;
        *out=(GLint)(pname==GL_TEXTURE_BINDING_RECTANGLE?m->texture_rect[u]:m->texture_2d[u]);
    } else glGetIntegerv(pname,out);
}
/* CoreAnimation on iOS 16 invokes these diagnostic/hint APPLE entry points
 * routinely. Treating them as non-fatal no-ops (as in ios-sweet_k6a) avoids
 * permanently poisoning the EAGLSharegroup on the first frame. */
void sgfx_ui_FramebufferParameterivAPPLE(void *context,GLenum target,GLenum pname,const GLint *params)
{(void)target;(void)pname;(void)params;(void)sgfx_ui_bind(context);}
void sgfx_ui_GetFramebufferParameterivAPPLE(void *context,GLenum target,GLenum pname,GLint *params)
{(void)target;(void)pname;if(params)*params=0;(void)sgfx_ui_bind(context);}
void sgfx_ui_LabelObjectWithResponsibleProcessAPPLE(void *context,GLenum object,GLuint name,GLint process)
{(void)object;(void)name;(void)process;(void)sgfx_ui_bind(context);}
