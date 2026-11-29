/*
 * ojbs heapscan v6g — global collect + single diff + magnitude filter
 *
 * Phase 1: Find PL, score TArrays, extract dominant vtable.
 * Phase 2: Follow ALL G0 actors to cell-level TArrays.
 *          Collect every position from every cell (no sleeping).
 * Phase 3: Sleep 5 seconds.
 * Phase 4: Re-read ALL collected positions, report movers.
 *
 * Build: aarch64-linux-gnu-gcc -static -O2 -std=c11 heapscan.c -lm -o heapscan
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <dirent.h>
#include <time.h>
#include <sys/uio.h>

#define MODULE_NAME   "libUnreal.so"
#define GWORLD_RVA    0x19cec360
#define DETAIL_PATH   "/data/local/tmp/ojbs/heapscan_detail.txt"
#define DELAY_SEC     15
#define MAX_MOD_PAGES 512
#define MAX_ACTORS    5000
#define MAX_GROUPS    400
#define PROBE_PER_GRP 50
#define ABUF_SZ       0x500
#define SBUF_SZ       0x500
#define MAX_SUBS      15
#define MAX_SPOS      50000

static pid_t g_pid;
static FILE *g_det;

static bool mr(uint64_t a, void *b, size_t l) {
    struct iovec loc={b,l}, rem={(void*)a,l};
    return process_vm_readv(g_pid,&loc,1,&rem,1,0)==(ssize_t)l;
}
static bool rp(uint64_t a, uint64_t *o) { *o=0; return mr(a,o,8); }
static bool rf(uint64_t a, float *o)    { *o=0; return mr(a,o,4); }
static bool pp(uint64_t p) {
    return p>0x100000ULL && p<0x7fffffffffffULL && (p&7)==0;
}

typedef struct { uint64_t s, e; } reg_t;
static reg_t *g_mp; static int g_nmp;

static pid_t find_pid(const char *nm) {
    DIR *d=opendir("/proc"); if(!d) return 0;
    struct dirent *e; pid_t f=0;
    while((e=readdir(d))!=NULL) {
        if(e->d_name[0]<'0'||e->d_name[0]>'9') continue;
        char p[300]; snprintf(p,sizeof(p),"/proc/%s/cmdline",e->d_name);
        FILE *fp=fopen(p,"r"); if(!fp) continue;
        char c[256]={0}; size_t nr=fread(c,1,255,fp); (void)nr; fclose(fp);
        if(strstr(c,nm)){f=(pid_t)atoi(e->d_name);break;}
    }
    closedir(d); return f;
}

static bool find_module(const char *nm, uint64_t *base, uint64_t *sz) {
    char p[64]; snprintf(p,sizeof(p),"/proc/%d/maps",g_pid);
    FILE *f=fopen(p,"r"); if(!f) return false;
    *base=0; uint64_t end=0; char l[512];
    while(fgets(l,sizeof(l),f)){
        if(!strstr(l,nm)) continue;
        uint64_t lo,hi; if(sscanf(l,"%lx-%lx",&lo,&hi)!=2) continue;
        if(*base==0||lo<*base)*base=lo;
        if(hi>end)end=hi;
    }
    fclose(f); if(*base==0) return false;
    *sz=end-*base; return true;
}

static int collect_mod_pages(const char *nm, reg_t *o, int mx) {
    char p[64]; snprintf(p,sizeof(p),"/proc/%d/maps",g_pid);
    FILE *f=fopen(p,"r"); if(!f) return 0;
    int n=0; char l[512];
    while(fgets(l,sizeof(l),f)&&n<mx){
        if(!strstr(l,nm)) continue;
        uint64_t lo,hi; if(sscanf(l,"%lx-%lx",&lo,&hi)==2){
            o[n].s=lo; o[n].e=hi; n++;}
    }
    fclose(f); return n;
}

static bool in_mp(uint64_t a, reg_t *mp, int nmp) {
    for(int i=0;i<nmp;i++) if(a>=mp[i].s&&a<mp[i].e) return true;
    return false;
}

static bool looks_like_string(const uint8_t *buf, int off, int len) {
    int printable=0, total=0;
    int s=(off>16)?off-16:0;
    int e=(off+28<len)?off+28:len;
    for(int i=s;i<e;i++){
        total++;
        if((buf[i]>=0x20&&buf[i]<=0x7E)||buf[i]==0) printable++;
    }
    return total>0 && printable*100/total>65;
}

static int score_diversity(uint64_t arr_data, uint32_t cnt) {
    int sn=cnt>200?200:(int)cnt;
    uint64_t *sp=calloc(sn,8);
    if(!mr(arr_data,sp,sn*8)){free(sp);return 0;}
    uint64_t uv[100]; int nuv=0;
    for(int i=0;i<sn;i++){
        if(!pp(sp[i])) continue;
        uint64_t vt=0;
        if(!rp(sp[i],&vt)||!in_mp(vt,g_mp,g_nmp)) continue;
        bool dup=false;
        for(int v=0;v<nuv;v++) if(uv[v]==vt){dup=true;break;}
        if(!dup&&nuv<100) uv[nuv++]=vt;
    }
    free(sp);
    return nuv;
}

static void hexline(FILE *f, const uint8_t *b, int off) {
    fprintf(f,"  +%03x: ",off);
    for(int i=0;i<32;i++){fprintf(f,"%02x",b[off+i]);if(i%8==7)fprintf(f," ");}
    fprintf(f,"\n");
}

typedef struct { uint64_t vt; int count; } grp_t;

typedef struct {
    uint64_t actor;
    uint64_t sub;
    uint32_t sub_off;
    uint32_t pos_off;
    uint8_t  is_dbl;
    int8_t   cell;
    uint64_t vt;
    double   x, y, z;
} spos_t;

static spos_t *g_spos;
static int     g_nspos;

static void store_pos(uint64_t actor, uint64_t sub, int sub_off, int pos_off,
                      bool is_dbl, double x, double y, double z, int cell, uint64_t vt) {
    if(g_nspos>=MAX_SPOS) return;
    double m=sqrt(x*x+y*y+z*z);
    if(m<500||m>5e6) return;
    int big=(fabs(x)>50)+(fabs(y)>50)+(fabs(z)>50);
    if(big<2) return;
    g_spos[g_nspos++]=(spos_t){actor,sub,(uint32_t)sub_off,(uint32_t)pos_off,
                               is_dbl?1:0,(int8_t)cell,vt,x,y,z};
}

static void collect_array(const char *label, uint64_t arr_data, uint32_t arr_cnt, int cell_idx) {
    uint32_t cnt=arr_cnt;
    if(cnt>MAX_ACTORS) cnt=MAX_ACTORS;

    uint64_t *actors=calloc(cnt,8);
    uint64_t *vtabs=calloc(cnt,8);
    mr(arr_data,actors,cnt*8);

    int valid=0;
    for(uint32_t i=0;i<cnt;i++){
        if(!pp(actors[i])){vtabs[i]=0;continue;}
        uint64_t vt=0;
        if(rp(actors[i],&vt)&&in_mp(vt,g_mp,g_nmp)){
            vtabs[i]=vt; valid++;
        } else vtabs[i]=0;
    }

    grp_t groups[MAX_GROUPS]; int ngroups=0;
    for(uint32_t i=0;i<cnt;i++){
        if(!vtabs[i]) continue;
        int f=-1;
        for(int g=0;g<ngroups;g++) if(groups[g].vt==vtabs[i]){f=g;break;}
        if(f>=0) groups[f].count++;
        else if(ngroups<MAX_GROUPS) groups[ngroups++]=(grp_t){vtabs[i],1};
    }

    fprintf(g_det,"[%s] valid=%d groups=%d\n",label,valid,ngroups);
    fprintf(stderr,"  [%s] valid=%d groups=%d",label,valid,ngroups);

    int probed=0;
    for(int g=0;g<ngroups&&g<60;g++){
        int gp=0;
        for(uint32_t i=0;i<cnt&&gp<PROBE_PER_GRP;i++){
            if(vtabs[i]!=groups[g].vt) continue;
            gp++;
            uint8_t abuf[ABUF_SZ];
            if(!mr(actors[i],abuf,ABUF_SZ)) continue;

            for(int off=0;off+24<=ABUF_SZ;off+=8){
                double x,y,z;
                memcpy(&x,abuf+off,8); memcpy(&y,abuf+off+8,8); memcpy(&z,abuf+off+16,8);
                if(isfinite(x)&&isfinite(y)&&isfinite(z)){
                    if(!looks_like_string(abuf,off,ABUF_SZ))
                        store_pos(actors[i],0,0,off,true,x,y,z,cell_idx,vtabs[i]);
                }
            }

            for(int soff=0x28;soff+8<=ABUF_SZ;soff+=8){
                uint64_t sub; memcpy(&sub,abuf+soff,8);
                if(!pp(sub)||in_mp(sub,g_mp,g_nmp)||sub==actors[i]) continue;
                uint8_t sbuf[SBUF_SZ];
                if(!mr(sub,sbuf,SBUF_SZ)) continue;
                for(int poff=0;poff+24<=SBUF_SZ;poff+=8){
                    double x,y,z;
                    memcpy(&x,sbuf+poff,8); memcpy(&y,sbuf+poff+8,8); memcpy(&z,sbuf+poff+16,8);
                    if(isfinite(x)&&isfinite(y)&&isfinite(z)){
                        if(!looks_like_string(sbuf,poff,SBUF_SZ))
                            store_pos(actors[i],sub,soff,poff,true,x,y,z,cell_idx,vtabs[i]);
                    }
                }
            }
            probed++;
        }
    }

    fprintf(stderr," stored=%d (total %d)\n",g_nspos,g_nspos);
    free(actors); free(vtabs);
}

static int diff_all(int diff_sec) {
    fprintf(stderr,"\n--- Diffing %d positions (%ds) ---\n",g_nspos,diff_sec);
    sleep(diff_sec);

    typedef struct {
        uint64_t actor; uint64_t sub; uint64_t vt;
        int cell; int sub_off; int pos_off;
        double ox,oy,oz, nx,ny,nz, delta;
    } mover_t;

    mover_t *movers=calloc(5000,sizeof(mover_t));
    int nmov=0;

    for(int i=0;i<g_nspos;i++){
        spos_t *sp=&g_spos[i];
        uint64_t base=sp->sub ? sp->sub : sp->actor;
        double nx,ny,nz;
        uint8_t buf[24];
        if(!mr(base+sp->pos_off,buf,24)) continue;
        if(sp->is_dbl){
            memcpy(&nx,buf,8); memcpy(&ny,buf+8,8); memcpy(&nz,buf+16,8);
        } else {
            float fx,fy,fz;
            memcpy(&fx,buf,4); memcpy(&fy,buf+4,4); memcpy(&fz,buf+8,4);
            nx=fx; ny=fy; nz=fz;
        }
        if(!isfinite(nx)||!isfinite(ny)||!isfinite(nz)) continue;
        /* reject freed/corrupted memory — same magnitude gate as store_pos */
        double nm=sqrt(nx*nx+ny*ny+nz*nz);
        if(nm<500||nm>5e6) continue;
        if(fabs(nx)>5e5||fabs(ny)>5e5||fabs(nz)>5e5) continue;
        double d=fabs(nx-sp->x)+fabs(ny-sp->y)+fabs(nz-sp->z);
        if(d<1.0) continue;
        if(fabs(nx)<0.1&&fabs(ny)<0.1) continue;

        bool dup=false;
        for(int m=0;m<nmov;m++){
            if(movers[m].sub==base && movers[m].pos_off==sp->pos_off){dup=true;break;}
        }
        if(dup) continue;
        if(nmov<5000){
            movers[nmov++]=(mover_t){sp->actor,sp->sub,sp->vt,sp->cell,
                                     (int)sp->sub_off,(int)sp->pos_off,
                                     sp->x,sp->y,sp->z,nx,ny,nz,d};
        }
    }

    for(int i=0;i<nmov-1;i++)
        for(int j=i+1;j<nmov;j++)
            if(movers[j].delta>movers[i].delta){
                mover_t t=movers[i]; movers[i]=movers[j]; movers[j]=t;
            }

    fprintf(stderr,"\n=== MOVERS: %d (deduplicated) ===\n",nmov);
    fprintf(g_det,"\n=== MOVERS: %d ===\n",nmov);

    uint64_t seen_actors[200]; int nseen=0;
    int unique_actors=0;

    for(int m=0;m<nmov&&m<100;m++){
        mover_t *mv=&movers[m];
        bool sa=false;
        for(int s=0;s<nseen;s++) if(seen_actors[s]==mv->actor){sa=true;break;}
        if(!sa&&nseen<200){seen_actors[nseen++]=mv->actor;unique_actors++;}

        fprintf(g_det,"  cell=%d actor=0x%llx vt=0x%llx",
                mv->cell,(unsigned long long)mv->actor,(unsigned long long)mv->vt);
        if(mv->sub)
            fprintf(g_det," sub=0x%llx(+0x%x)",(unsigned long long)mv->sub,mv->sub_off);
        fprintf(g_det," +0x%x: (%.1f,%.1f,%.1f)->(%.1f,%.1f,%.1f) d=%.1f\n",
                mv->pos_off,mv->ox,mv->oy,mv->oz,mv->nx,mv->ny,mv->nz,mv->delta);

        if(m<30)
            fprintf(stderr,"  cell=%d vt=0x%llx %s+0x%x: (%.0f,%.0f,%.0f)->(%.0f,%.0f,%.0f) d=%.0f\n",
                    mv->cell,(unsigned long long)mv->vt,
                    mv->sub?"sub":"dir",mv->pos_off,
                    mv->ox,mv->oy,mv->oz,mv->nx,mv->ny,mv->nz,mv->delta);
    }

    fprintf(stderr,"\nUnique moving actors: %d\n",unique_actors);
    fprintf(g_det,"Unique moving actors: %d\n",unique_actors);

    uint64_t mvt[100]; int mvc[100]; int nmvt=0;
    for(int m=0;m<nmov;m++){
        int f=-1;
        for(int v=0;v<nmvt;v++) if(mvt[v]==movers[m].vt){f=v;break;}
        if(f>=0) mvc[f]++;
        else if(nmvt<100){mvt[nmvt]=movers[m].vt;mvc[nmvt]=1;nmvt++;}
    }
    fprintf(g_det,"\nMover vtable summary:\n");
    for(int v=0;v<nmvt;v++)
        fprintf(g_det,"  vt=0x%llx moves=%d\n",(unsigned long long)mvt[v],mvc[v]);

    free(movers);
    return nmov;
}

int main(void) {
    fprintf(stderr,"=== ojbs heapscan v6g — global collect + mag filter ===\n\n");
    fprintf(stderr,"DEVI ESSERE IN PARTITA e MUOVERTI TANTO!\n");
    fprintf(stderr,"Corri, salta, gira — NON stare fermo!\n");
    fprintf(stderr,"Lo scanner parte tra %d secondi...\n\n",DELAY_SEC);
    for(int s=DELAY_SEC;s>0;s--){fprintf(stderr,"\r  %d...  ",s);fflush(stderr);sleep(1);}
    fprintf(stderr,"\r  VIA!    \n\n");

    g_pid=find_pid("com.epicgames.fortnite");
    if(!g_pid){fprintf(stderr,"[!] Fortnite non trovato\n");return 1;}

    uint64_t mb=0,msz=0;
    if(!find_module(MODULE_NAME,&mb,&msz)){fprintf(stderr,"[!] modulo non trovato\n");return 1;}

    reg_t mpage[MAX_MOD_PAGES];
    int nmp=collect_mod_pages(MODULE_NAME,mpage,MAX_MOD_PAGES);
    g_mp=mpage; g_nmp=nmp;

    g_det=fopen(DETAIL_PATH,"w");
    if(!g_det){fprintf(stderr,"[!] no file\n");return 1;}
    fprintf(g_det,"=== heapscan v6g global collect + mag filter ===\nPID:%d\n\n",g_pid);

    g_spos=calloc(MAX_SPOS,sizeof(spos_t));
    g_nspos=0;

    uint64_t world=0; rp(mb+GWORLD_RVA,&world);
    if(!world){fprintf(stderr,"[!] GWorld NULL\n");fclose(g_det);return 1;}

    uint64_t gi=0; rp(world+0x170,&gi);
    uint64_t lpd=0; if(gi) rp(gi+0x168,&lpd);
    uint64_t lp0=0; if(lpd) rp(lpd,&lp0);
    uint64_t pc=0;  if(lp0) rp(lp0+0x20,&pc);
    uint64_t pcm=0; if(pc) rp(pc+0x338,&pcm);
    if(pcm&&pp(pcm)){float f=0;rf(pcm+0x15B0,&f);if(f<30||f>150)pcm=0;}

    fprintf(stderr,"world=0x%llx pc=0x%llx pcm=0x%llx\n",
            (unsigned long long)world,(unsigned long long)pc,(unsigned long long)pcm);
    fprintf(g_det,"world=0x%llx pc=0x%llx pcm=0x%llx\n\n",
            (unsigned long long)world,(unsigned long long)pc,(unsigned long long)pcm);

    /* ---- Find PersistentLevel (best diversity) ---- */
    uint8_t world_buf[0x800];
    if(!mr(world,world_buf,0x800)){fprintf(stderr,"[!] can't read world\n");fclose(g_det);return 1;}

    uint64_t pl=0;
    uint8_t pl_buf[0x600];
    {
        typedef struct { uint64_t addr; uint32_t wo; int bdiv; } plc_t;
        plc_t plc[20]; int nplc=0;
        uint8_t (*pbufs)[0x600]=calloc(20,0x600);

        for(uint32_t wo=0x280;wo<=0x380;wo+=8){
            uint64_t cand; memcpy(&cand,world_buf+wo,8);
            if(!pp(cand)) continue;
            bool dup=false;
            for(int i=0;i<nplc;i++) if(plc[i].addr==cand){dup=true;break;}
            if(dup) continue;
            uint8_t lbuf[0x600];
            if(!mr(cand,lbuf,0x600)) continue;
            int bdiv=0;
            for(int ao=0;ao+16<=0x600;ao+=8){
                uint64_t dptr; uint32_t cnt,cap;
                memcpy(&dptr,lbuf+ao,8);
                memcpy(&cnt,lbuf+ao+8,4);
                memcpy(&cap,lbuf+ao+12,4);
                if(!pp(dptr)||cnt<10||cnt>50000||cap<cnt||cap>100000) continue;
                uint64_t elems[3];
                if(!mr(dptr,elems,24)) continue;
                int v=0; for(int j=0;j<3;j++) if(pp(elems[j])) v++;
                if(v<2) continue;
                int div=score_diversity(dptr,cnt);
                if(div>bdiv) bdiv=div;
            }
            if(nplc<20){
                plc[nplc]=(plc_t){cand,wo,bdiv};
                memcpy(pbufs[nplc],lbuf,0x600);
                fprintf(g_det,"  PL cand: world+0x%x div=%d\n",wo,bdiv);
                nplc++;
            }
        }
        int bp=-1;
        for(int i=0;i<nplc;i++) if(bp<0||plc[i].bdiv>plc[bp].bdiv) bp=i;
        if(bp>=0){
            pl=plc[bp].addr;
            memcpy(pl_buf,pbufs[bp],0x600);
            fprintf(stderr,"PL=0x%llx (world+0x%x) div=%d\n",
                    (unsigned long long)pl,plc[bp].wo,plc[bp].bdiv);
            fprintf(g_det,"PL=0x%llx (world+0x%x) div=%d\n\n",
                    (unsigned long long)pl,plc[bp].wo,plc[bp].bdiv);
        }
        free(pbufs);
    }
    if(!pl){fprintf(stderr,"[!] PL non trovato\n");fclose(g_det);return 1;}

    /* ---- Find best TArray in PL ---- */
    typedef struct { int off; uint64_t data; uint32_t cnt; int div; } tarr_t;
    tarr_t pl_arrs[30]; int npl_arrs=0;
    for(int ao=0;ao+16<=0x600&&npl_arrs<30;ao+=8){
        uint64_t dptr; uint32_t cnt,cap;
        memcpy(&dptr,pl_buf+ao,8);
        memcpy(&cnt,pl_buf+ao+8,4);
        memcpy(&cap,pl_buf+ao+12,4);
        if(!pp(dptr)||cnt<10||cnt>50000||cap<cnt||cap>100000) continue;
        uint64_t elems[5];
        if(!mr(dptr,elems,40)) continue;
        int v=0; for(int j=0;j<5;j++) if(pp(elems[j])) v++;
        if(v<3) continue;
        int div=score_diversity(dptr,cnt);
        pl_arrs[npl_arrs++]=(tarr_t){ao,dptr,cnt,div};
        fprintf(stderr,"  PL+0x%x: cnt=%u div=%d\n",ao,cnt,div);
    }

    int best=-1;
    for(int i=0;i<npl_arrs;i++){
        if(best<0||pl_arrs[i].div>pl_arrs[best].div||
           (pl_arrs[i].div==pl_arrs[best].div&&pl_arrs[i].cnt>pl_arrs[best].cnt))
            best=i;
    }
    if(best<0||pl_arrs[best].div<2){
        fprintf(stderr,"[!] no diverse TArray in PL\n");fclose(g_det);return 1;
    }

    /* ---- Extract dominant vtable from PL best TArray ---- */
    uint64_t dom_vt=0; int dom_cnt=0;
    {
        uint32_t cnt=pl_arrs[best].cnt; if(cnt>500) cnt=500;
        uint64_t *tmp=calloc(cnt,8);
        mr(pl_arrs[best].data,tmp,cnt*8);
        uint64_t vts[200]; int vtc[200]; int nvt=0;
        for(uint32_t i=0;i<cnt;i++){
            if(!pp(tmp[i])) continue;
            uint64_t vt=0;
            if(!rp(tmp[i],&vt)||!in_mp(vt,g_mp,g_nmp)) continue;
            int f=-1;
            for(int v=0;v<nvt;v++) if(vts[v]==vt){f=v;break;}
            if(f>=0) vtc[f]++;
            else if(nvt<200){vts[nvt]=vt;vtc[nvt]=1;nvt++;}
        }
        for(int i=0;i<nvt;i++) if(vtc[i]>dom_cnt){dom_cnt=vtc[i];dom_vt=vts[i];}
        free(tmp);
    }
    fprintf(stderr,"Dom vtable: 0x%llx cnt=%d\n\n",(unsigned long long)dom_vt,dom_cnt);
    fprintf(g_det,"Dom vtable: 0x%llx cnt=%d\n\n",(unsigned long long)dom_vt,dom_cnt);

    /* ---- Collect PL actors ---- */
    fprintf(stderr,"--- Collecting PL actors ---\n");
    {
        char label[64];
        snprintf(label,sizeof(label),"PL+0x%x(d=%d)",pl_arrs[best].off,pl_arrs[best].div);
        collect_array(label,pl_arrs[best].data,pl_arrs[best].cnt,-1);
    }

    /* ---- Collect G0 (streaming cell) actors ---- */
    if(!dom_vt||dom_cnt<5){
        fprintf(stderr,"No dominant class (cnt=%d), skipping cells\n",dom_cnt);
        goto do_diff;
    }

    uint32_t pl_cnt=pl_arrs[best].cnt;
    if(pl_cnt>MAX_ACTORS) pl_cnt=MAX_ACTORS;
    uint64_t *pl_actors=calloc(pl_cnt,8);
    mr(pl_arrs[best].data,pl_actors,pl_cnt*8);

    uint64_t g0_list[100]; int ng0=0;
    for(uint32_t i=0;i<pl_cnt&&ng0<100;i++){
        if(!pp(pl_actors[i])) continue;
        uint64_t vt=0;
        if(rp(pl_actors[i],&vt)&&vt==dom_vt) g0_list[ng0++]=pl_actors[i];
    }
    free(pl_actors);

    fprintf(stderr,"\n--- Following %d G0 actors ---\n",ng0);
    fprintf(g_det,"\n--- G0 actors: %d ---\n",ng0);

    int cells_found=0;
    for(int gi=0;gi<ng0&&gi<50;gi++){
        uint8_t abuf[0x600];
        if(!mr(g0_list[gi],abuf,0x600)) continue;

        for(int off=0x20;off+8<=0x600;off+=8){
            uint64_t ptr; memcpy(&ptr,abuf+off,8);
            if(!pp(ptr)||ptr==g0_list[gi]||in_mp(ptr,g_mp,g_nmp)) continue;

            uint8_t tbuf[0x600];
            if(!mr(ptr,tbuf,0x600)) continue;

            for(int tao=0;tao+16<=0x600;tao+=8){
                uint64_t dptr; uint32_t tcnt,tcap;
                memcpy(&dptr,tbuf+tao,8);
                memcpy(&tcnt,tbuf+tao+8,4);
                memcpy(&tcap,tbuf+tao+12,4);
                if(!pp(dptr)||tcnt<15||tcnt>50000||tcap<tcnt||tcap>100000) continue;

                uint64_t elems[5];
                if(!mr(dptr,elems,40)) continue;
                int v=0; for(int j=0;j<5;j++) if(pp(elems[j])) v++;
                if(v<3) continue;

                int div=score_diversity(dptr,tcnt);
                if(div<3) continue;

                char label[80];
                snprintf(label,sizeof(label),"cell%d(G0[%d]+0x%x->+0x%x,d=%d)",
                         cells_found,gi,off,tao,div);

                fprintf(stderr,"\n  CELL %d: %s cnt=%u\n",cells_found,label,tcnt);
                fprintf(g_det,"\nCELL %d: %s cnt=%u\n",cells_found,label,tcnt);

                collect_array(label,dptr,tcnt,cells_found);
                cells_found++;
                goto next_g0;
            }
        }
        next_g0:;
    }

    /* ---- Phase 3: 2-hop fallback ---- */
    if(cells_found<3){
        fprintf(stderr,"\n--- 2-hop fallback ---\n");
        for(int gi=0;gi<ng0&&gi<10&&cells_found<10;gi++){
            uint8_t abuf[0x600];
            if(!mr(g0_list[gi],abuf,0x600)) continue;
            for(int off=0x20;off+8<=0x600;off+=8){
                uint64_t p1; memcpy(&p1,abuf+off,8);
                if(!pp(p1)||p1==g0_list[gi]||in_mp(p1,g_mp,g_nmp)) continue;
                uint8_t h1[0x400];
                if(!mr(p1,h1,0x400)) continue;
                for(int h1o=0;h1o+8<=0x400;h1o+=8){
                    uint64_t p2; memcpy(&p2,h1+h1o,8);
                    if(!pp(p2)||p2==p1||p2==g0_list[gi]||in_mp(p2,g_mp,g_nmp)) continue;
                    uint8_t h2[0x600];
                    if(!mr(p2,h2,0x600)) continue;
                    for(int tao=0;tao+16<=0x600;tao+=8){
                        uint64_t dptr; uint32_t tcnt,tcap;
                        memcpy(&dptr,h2+tao,8);
                        memcpy(&tcnt,h2+tao+8,4);
                        memcpy(&tcap,h2+tao+12,4);
                        if(!pp(dptr)||tcnt<15||tcnt>50000||tcap<tcnt||tcap>100000) continue;
                        uint64_t elems[3];
                        if(!mr(dptr,elems,24)) continue;
                        int v=0; for(int j=0;j<3;j++) if(pp(elems[j])) v++;
                        if(v<2) continue;
                        int div=score_diversity(dptr,tcnt);
                        if(div<3) continue;
                        char label[80];
                        snprintf(label,sizeof(label),"cell2h_%d(d=%d)",cells_found,div);
                        collect_array(label,dptr,tcnt,cells_found);
                        cells_found++;
                        goto next_g0_2h;
                    }
                }
            }
            next_g0_2h:;
        }
    }

    do_diff:
    fprintf(stderr,"\n=============================\n");
    fprintf(stderr,"Collected: %d positions from %d cells\n",g_nspos,cells_found);
    fprintf(g_det,"\nCollected: %d positions from %d cells\n",g_nspos,cells_found);

    int nmov=diff_all(5);

    fprintf(stderr,"\n=============================\n");
    fprintf(stderr,"=== RISULTATO ===\n");
    fprintf(stderr,"Celle: %d | Posizioni: %d | Movers: %d\n",cells_found,g_nspos,nmov);
    fprintf(stderr,"=============================\n");
    fprintf(stderr,"Dettagli: %s\n",DETAIL_PATH);
    fprintf(stderr,"Per mandare:\n  cat %s\n",DETAIL_PATH);

    fprintf(g_det,"\n--- SUMMARY ---\n");
    fprintf(g_det,"cells=%d positions=%d movers=%d\n",cells_found,g_nspos,nmov);

    free(g_spos);
    fclose(g_det);
    return 0;
}
