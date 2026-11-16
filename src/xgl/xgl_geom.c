// Vertex submission and batching (x_begin/x_vx/x_end/x_flush), viewport and
// depth range for the OpenGL x_* backend.

#include "xgl_internal.h"
#include <stddef.h>
#include <math.h>

static xt_pos *posarray;
static int     posarraysize;
static int     warnedprim,warnedmatrix;

int xgl_geom_create(void)
{
    glGenVertexArrays(1,&xg.vao);
    glGenBuffers(1,&xg.vbo);
    glBindVertexArray(xg.vao);
    glBindBuffer(GL_ARRAY_BUFFER,xg.vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,sizeof(xgl_vertex),(void *)offsetof(xgl_vertex,x));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1,4,GL_FLOAT,GL_FALSE,sizeof(xgl_vertex),(void *)offsetof(xgl_vertex,r));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2,2,GL_FLOAT,GL_FALSE,sizeof(xgl_vertex),(void *)offsetof(xgl_vertex,s1));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3,2,GL_FLOAT,GL_FALSE,sizeof(xgl_vertex),(void *)offsetof(xgl_vertex,s2));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(4,1,GL_FLOAT,GL_FALSE,sizeof(xgl_vertex),(void *)offsetof(xgl_vertex,zs));
    glEnableVertexAttribArray(5);
    glVertexAttribPointer(5,4,GL_FLOAT,GL_FALSE,sizeof(xgl_vertex),(void *)offsetof(xgl_vertex,c1));
    xg.batchn=xg.rimn=0;
    return 1;
}

void xgl_geom_destroy(void)
{
    if(xg.vbo) glDeleteBuffers(1,&xg.vbo);
    if(xg.vao) glDeleteVertexArrays(1,&xg.vao);
    xg.vbo=xg.vao=0;
    xg.batchn=xg.rimn=0;
}

// XGLIDE x_open: projection 90/0.9/65535; viewport defaults to the full target
void xgl_geom_default(void)
{
    xg.batchn=xg.rimn=0;
    xg.zdecal=1.0f;
    memset(&xg.as,0,sizeof(xg.as));
    x_viewport(0.0f,0.0f,(float)(xg.xs-1),(float)(xg.ys-1));
    x_projection(90.0f,0.9f,65535.0f);
}

/****************************************************************************
** viewport and depth
*/

// Flips x0/y0/x1/y1 (x_* coordinates: y runs down) to GL's bottom-left
// origin before truncating, exactly as XGLIDE api.c x_viewport did.
void x_viewport(float x0,float y0,float x1,float y1)
{
    x_flush();
    xg.view_x0=(int)x0;
    xg.view_x1=(int)x1;
    xg.view_y0=(int)((xg.ys-1)-y1);
    xg.view_y1=(int)((xg.ys-1)-y0);
}

// The RDP scissor (SETSCISSOR), in x_* coordinates with exclusive x1/y1:
// drawing outside it is dropped. Majora's Mask letterboxes by scissoring the
// scene to (0,32)-(320,208); without it the scene covered the black bars.
void x_scissor(int on,float x0,float y0,float x1,float y1)
{
    x_flush();
    xg.sc_on=on;
    xg.sc_x0=(int)(x0+0.5f);
    xg.sc_x1=(int)(x1+0.5f);
    xg.sc_y0=xg.ys-(int)(y1+0.5f);
    xg.sc_y1=xg.ys-(int)(y0+0.5f);
}

void xgl_applyviewport(void)
{
    int w=xg.view_x1-xg.view_x0+1;
    int h=xg.view_y1-xg.view_y0+1;
    int y=xg.view_y0;
    int sx0,sy0,sx1,sy1;
    if(w<1) w=1;
    if(h<1) h=1;
    glViewport(xg.view_x0,y,w,h);
    glEnable(GL_SCISSOR_TEST);
    // the whole viewport, x1/y1 exclusive. XGLIDE's grClipWindow took the
    // inclusive corner as its exclusive max and lost the right column and
    // top row: 1:1 render-to-texture pictures kept a column of RDRAM garbage
    // (Pokemon Stadium's Game Pak Check cards, VS screen pictures).
    sx0=xg.view_x0; sx1=xg.view_x0+w;
    sy0=y;          sy1=y+h;
    if(xg.sc_on)
    {
        if(sx0<xg.sc_x0) sx0=xg.sc_x0;
        if(sy0<xg.sc_y0) sy0=xg.sc_y0;
        if(sx1>xg.sc_x1) sx1=xg.sc_x1;
        if(sy1>xg.sc_y1) sy1=xg.sc_y1;
        if(sx1<sx0) sx1=sx0;
        if(sy1<sy0) sy1=sy0;
    }
    glScissor(sx0,sy0,sx1-sx0,sy1-sy0);
}

void xgl_applydepth(void)
{
    float n=xg.znear,f=xg.zfar;
    float a=(f+n)/(f-n);
    float b=-2.0f*f*n/(f-n);
    glUniform1f(xg.u_deptha,a);
    glUniform1f(xg.u_depthb,b*xg.zdecal);
    glUniform2f(xg.u_flip,xg.flipx?-1.0f:1.0f,xg.flipy?-1.0f:1.0f);
}

// A viewport with a negative scale shows its picture mirrored (Ridge Racer
// 64's rear-view mirror: x scale -62). GL takes only a positive size, so
// the vertices are mirrored inside it instead.
void x_viewflip(int fx,int fy)
{
    if(fx==xg.flipx && fy==xg.flipy) return;
    x_flush();
    xg.flipx=fx;
    xg.flipy=fy;
}

// The .NoN microcodes ("no near clipping") don't cut triangles at the near
// plane: what lies between the eye and the plane is drawn with its depth
// clamped to 0 by the RDP. GL would clip it away. Depth clamping keeps it
// (RT64 depthClampNear for NoN); w<0 is still cut by the x/y planes.
// Clay Fighter 63 1/3's sea disc runs under the camera: without this the
// bottom half of its intro was black.
void x_depthclamp(int on)
{
    on=on?1:0;
    if(on==xg.depthclamp) return;
    x_flush();
    xg.depthclamp=on;
}

// In XFORM_MODE_NONE only the depth range of the projection matters.
void x_projection(float fov,float znear,float zfar)
{
    (void)fov;
    x_flush();
    xg.znear=znear;
    xg.zfar =zfar;
}

void x_frustum(float xmin,float xmax,float ymin,float ymax,float znear,float zfar)
{
    (void)xmin; (void)xmax; (void)ymin; (void)ymax;
    x_projection(90.0f,znear,zfar);
}

void x_ortho(float xmin,float ymin,float xmax,float ymax,float znear,float zfar)
{
    (void)xmin; (void)xmax; (void)ymin; (void)ymax;
    x_projection(0.0f,znear,zfar);
}

int x_zrange(float znear,float zfar)
{
    x_projection(90.0f,znear,zfar);
    return 0;
}

int x_zdecal(float factor)
{
    x_flush();
    xg.zdecal=factor;
    return 0;
}

// Matrices: UltraHLE passes NULL only. Anything else is logged and ignored.
static void matrixwarning(xt_matrix *m)
{
    if(m && !warnedmatrix)
    {
        x_log("xgl: non-NULL matrices are not supported; ignored\n");
        warnedmatrix=1;
    }
}

void x_projmatrix(xt_matrix *m)    { x_flush(); matrixwarning(m); }
void x_cameramatrix(xt_matrix *m)  { matrixwarning(m); }
void x_matrix(xt_matrix *m)
{
    x_flush();
    matrixwarning(m);
    if(m) memcpy(xg.matrix,m,sizeof(xg.matrix));
    else  memset(xg.matrix,0,sizeof(xg.matrix));
}
void x_getmatrix(xt_matrix *m)     { memcpy(m,xg.matrix,sizeof(xg.matrix)); }

/****************************************************************************
** primitive assembly: triangle lists in the vertex order XGLIDE used
** (fxgeom.c vertexdata())
*/

static int assemble(xgl_assembler *as,const xgl_vertex *v,xgl_vertex out[6])
{
    int i=as->count++;

    if(i==0) as->first=*v;
    as->prev[0]=as->prev[1];
    as->prev[1]=as->prev[2];
    as->prev[2]=as->prev[3];
    as->prev[3]=*v;

    switch(as->type)
    {
    case X_TRIANGLES:
        if(i%3!=2) return 0;
        out[0]=as->prev[1]; out[1]=as->prev[2]; out[2]=as->prev[3];
        return 3;
    case X_TRISTRIP:
    case X_QUADSTRIP:
        if(i<2) return 0;
        if(as->flip) { out[0]=as->prev[2]; out[1]=as->prev[1]; }
        else         { out[0]=as->prev[1]; out[1]=as->prev[2]; }
        out[2]=as->prev[3];
        as->flip^=1;
        return 3;
    case X_TRIFAN:
    case X_POLYGON:
        if(i<2) return 0;
        out[0]=as->first; out[1]=as->prev[2]; out[2]=as->prev[3];
        return 3;
    case X_QUADS:
        if(i%4!=3) return 0;
        out[0]=as->prev[0]; out[1]=as->prev[1]; out[2]=as->prev[2];
        out[3]=as->prev[0]; out[4]=as->prev[2]; out[5]=as->prev[3];
        return 6;
    default:
        return 0;   // points and lines: not used by UltraHLE
    }
}

/****************************************************************************
** triangle growth (x_growtris)
**
** The RDP draws every pixel a triangle covers any part of; GL only those
** whose centre is inside. Games leave sub-pixel gaps between pieces that the
** RDP fills: Mario Party 3's minigame board is 8 strips 37 units wide placed
** 37.5 apart, a quarter pixel at 320x240, and drawn larger every join showed
** as a dotted line of what lies behind. Each edge moves out by xg.grow target
** pixels along the axes (|nx|+|ny|, as a pixel's square reaches it), below
** half a pixel so edges on the pixel grid cover the same pixels as before.
** The new corners take their attributes from the original triangle, the
** perspective ones through 1/w, color and raw z linearly as the shader does.
**
** The grown rim must only fill what nothing else covers. A grown triangle
** drawn in place of the original put its rim in front of its neighbours
** wherever the surface bends away (any convex mesh) and over whatever is
** laid on it later: Conker's eyeballs are opaque quads with the eyelids
** drawn over them as decals, and a dotted white outline of eyeball showed
** around each eye; the faces of the N64 logo outlined each other. So with
** a depth test and depth writes the triangle is drawn as given and the
** grown copy after the batch (xg.rim), XGL_RIMBACK of the way further back:
** it loses to every surface that meets it there and still covers what lies
** well behind a gap. Decal draws and draws without a depth test have no
** such order to rely on and are grown in place as before.
*/
#define XGL_RIMBACK 0.004f  // of the distance to the eye; 0.4 pixel of a
                            // neighbour's slope is a few times less

// x more than a tenth of the corners' range outside it (and more than a
// trace when they are all equal)
static int outside3(float x,float a,float b,float c)
{
    float lo=fminf(a,fminf(b,c)),hi=fmaxf(a,fmaxf(b,c));
    float slack=0.1f*(hi-lo)+1e-4f*fmaxf(fabsf(lo),fabsf(hi))+1e-6f;
    return x<lo-slack || x>hi+slack;
}

// 1: grown, 0: left as it was
static int growtri(xgl_vertex *v)
{
    float hw=0.5f*(float)(xg.view_x1-xg.view_x0+1);
    float hh=0.5f*(float)(xg.view_y1-xg.view_y0+1);
    float px[3],py[3],nx[3],ny[3],c[3],qx[3],qy[3];
    float area,sgn,maxd=4.0f*xg.grow;
    xgl_vertex o[3];
    int   i,j,k,rawz=1;

    for(i=0;i<3;i++)
    {
        if(!(v[i].w>1e-6f)) return 0; // crossing the eye plane: as it is
        px[i]=v[i].x/v[i].w*hw;
        py[i]=v[i].y/v[i].w*hh;
        if(!X_HASZS(v[i].zs)) rawz=0;
    }
    area=(px[1]-px[0])*(py[2]-py[0])-(px[2]-px[0])*(py[1]-py[0]);
    if(fabsf(area)<1e-4f) return 0;
    sgn=area>0.0f?1.0f:-1.0f;
    // edge i runs from corner i to i+1; n points out of the triangle
    for(i=0;i<3;i++)
    {
        float ex,ey,len;
        j=(i+1)%3;
        ex=px[j]-px[i];
        ey=py[j]-py[i];
        len=sqrtf(ex*ex+ey*ey);
        if(len<1e-4f) return 0;
        nx[i]= ey/len*sgn;
        ny[i]=-ex/len*sgn;
        c[i]=nx[i]*px[i]+ny[i]*py[i]+xg.grow*(fabsf(nx[i])+fabsf(ny[i]));
    }
    // corner i where the moved edges i-1 and i meet, kept near the old one
    // at sharp corners
    for(i=0;i<3;i++)
    {
        float det,dx,dy,d;
        k=(i+2)%3;
        det=nx[k]*ny[i]-ny[k]*nx[i];
        if(fabsf(det)<1e-6f) return 0;
        qx[i]=(c[k]*ny[i]-ny[k]*c[i])/det;
        qy[i]=(nx[k]*c[i]-c[k]*nx[i])/det;
        dx=qx[i]-px[i];
        dy=qy[i]-py[i];
        d=sqrtf(dx*dx+dy*dy);
        if(d>maxd)
        {
            qx[i]=px[i]+dx*maxd/d;
            qy[i]=py[i]+dy*maxd/d;
        }
    }
    for(i=0;i<3;i++)
    {
        float b[3],kw[3],sum=0.0f,ix,iy;
        // barycentrics of the new corner in the old triangle (screen space)
        for(j=0;j<3;j++)
        {
            int j1=(j+1)%3,j2=(j+2)%3;
            b[j]=((px[j1]-qx[i])*(py[j2]-qy[i])-(px[j2]-qx[i])*(py[j1]-qy[i]))/area;
            kw[j]=b[j]/v[j].w;
            sum+=kw[j];
        }
        if(!(sum>1e-12f)) return 0;
        o[i]=v[i];  // flat inputs (c1) stay the corner's own
        o[i].w=1.0f/sum;
        // Preserve constant planes exactly. The independently rounded
        // barycentrics need not sum to one; even a one-ULP depth change can
        // make adjoining sprite strips fail GL_LEQUAL against each other
        // (Harvest Moon's clouds). Keep w constant too, since the shader
        // reconstructs clip z from zs*w before GL divides by w again.
        if(v[0].w==v[1].w && v[0].w==v[2].w) o[i].w=v[0].w;
        ix=qx[i]/hw;
        iy=qy[i]/hh;
        o[i].x=ix*o[i].w;
        o[i].y=iy*o[i].w;
        o[i].s1=o[i].t1=o[i].s2=o[i].t2=0.0f;
        o[i].r=o[i].g=o[i].b=o[i].a=0.0f;
        o[i].zs=rawz?0.0f:X_ZFROMW;
        for(j=0;j<3;j++)
        {
            float p=kw[j]/sum;
            o[i].s1+=p*v[j].s1; o[i].t1+=p*v[j].t1;
            o[i].s2+=p*v[j].s2; o[i].t2+=p*v[j].t2;
            o[i].r +=b[j]*v[j].r; o[i].g+=b[j]*v[j].g;
            o[i].b +=b[j]*v[j].b; o[i].a+=b[j]*v[j].a;
            if(rawz) o[i].zs+=b[j]*v[j].zs;
        }
        if(rawz && v[0].zs==v[1].zs && v[0].zs==v[2].zs) o[i].zs=v[0].zs;
        // A wall seen edge-on changes depth steeply across it (Mace's book
        // pages: two layers a pixel apart, w 995 and 1008); grown 0.4 pixel
        // its depth went far outside its own range and a dotted line of the
        // backdrop showed along the page's diagonal. Such a triangle stays as
        // it is. (Clamping the corners to the old values instead squeezed
        // every grown triangle's texture by the rim: Pokémon Stadium's Game
        // Pak Check pictures came out jagged.)
        if(outside3(o[i].w,v[0].w,v[1].w,v[2].w)) return 0;
        if(rawz && outside3(o[i].zs,v[0].zs,v[1].zs,v[2].zs)) return 0;
    }
    v[0]=o[0]; v[1]=o[1]; v[2]=o[2];
    return 1;
}

void x_growtris(float pixels)
{
    xg.grow=pixels>0.0f?pixels:0.0f;
}

void x_begin(int type)
{
    memset(&xg.as,0,sizeof(xg.as));
    xg.as.type=type;
    if((type==X_POINTS || type==X_LINES || type==X_POLYLINE) && !warnedprim)
    {
        x_log("xgl: points/lines are not supported; ignored\n");
        warnedprim=1;
    }
}

void x_end(void)
{
    xg.as.type=0;
}

void x_vx(xt_pos *p,xt_data *d)
{
    xgl_vertex v,out[6];
    int n,i;

    if(!xg.as.type) x_fatal("vertex without begin");
    v.x =p->x;   v.y =p->y;   v.w =p->z;
    v.r =d->r;   v.g =d->g;   v.b =d->b;   v.a=d->a;
    v.s1=d->t1s; v.t1=d->t1t;
    v.s2=d->t2s; v.t2=d->t2t;
    v.zs=d->zs;
    d->zs=X_ZFROMW; // per vertex: the next one takes its depth from w again
    if(d->t1clamp) memcpy(v.c1,d->t1c,sizeof(v.c1));
    else { v.c1[0]=v.c1[1]=1.0f; v.c1[2]=v.c1[3]=0.0f; }
    d->t1clamp=0;
    xgl_stats.in_vx++;

    n=assemble(&xg.as,&v,out);
    if(!n) return;
    if(xg.batchn+n>XGL_BATCHVX) x_flush();
    if(xg.grow>0.0f)
    {
        // behind the triangle itself where depth sorts it out (see above)
        int behind=xg.depthmask && xg.depthtest!=X_DISABLE && xg.depthtest!=0 &&
                   xg.zdecal<=1.0f && !(xg.geometry&X_WIRE);
        for(i=0;i<n;i+=3)
        {
            if(!behind) growtri(out+i);
            else
            {
                xgl_vertex *r=xg.rim+xg.rimn;
                r[0]=out[i]; r[1]=out[i+1]; r[2]=out[i+2];
                if(growtri(r)) xg.rimn+=3;
            }
        }
    }
    for(i=0;i<n;i++) xg.batch[xg.batchn++]=out[i];
    xgl_stats.in_tri+=n/3;
}

// Positions are used as given (XFORM_MODE_NONE), so the array is a copy.
void x_vxarray(xt_pos *src,int count,char *mask)
{
    (void)mask;
    posarraysize=0;
    if(!src || count<=0) return;
    posarray=realloc(posarray,count*sizeof(xt_pos));
    if(!posarray) x_fatal("out of memory");
    memcpy(posarray,src,count*sizeof(xt_pos));
    posarraysize=count;
}

void x_vxa(int arrayindex,xt_data *d)
{
    if(arrayindex<0 || arrayindex>=posarraysize) x_fatal("invalid vertex for x_vxa");
    x_vx(&posarray[arrayindex],d);
}

void x_flush(void)
{
    if(!xg.open || !xg.batchn)
    {
        xg.batchn=xg.rimn=0;
        return;
    }
    xgl_state_apply();
    glBindVertexArray(xg.vao);
    glBindBuffer(GL_ARRAY_BUFFER,xg.vbo);
    glBufferData(GL_ARRAY_BUFFER,xg.batchn*sizeof(xgl_vertex),xg.batch,GL_STREAM_DRAW);
    if(xg.rtton) xgl_rttdirty=1;
    glDrawArrays(GL_TRIANGLES,0,xg.batchn);
    xgl_stats.out_tri+=xg.batchn/3;
    if(xg.rimn)
    {
        glUniform1f(xg.u_rim,XGL_RIMBACK);
        glBufferData(GL_ARRAY_BUFFER,xg.rimn*sizeof(xgl_vertex),xg.rim,GL_STREAM_DRAW);
        glDrawArrays(GL_TRIANGLES,0,xg.rimn);
        glUniform1f(xg.u_rim,0.0f);
    }
    xg.batchn=xg.rimn=0;
#ifdef _DEBUG
    {
        GLenum e;
        while((e=glGetError())!=GL_NO_ERROR) x_log("xgl: GL error 0x%04X after draw\n",e);
    }
#endif
}
