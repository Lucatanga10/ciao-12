/*
 * ojbs heapscan v6e — streaming cell follow
 *
 * Phase 1: Find PL, score TArrays by diversity, probe for movers.
 * Phase 2: Follow dominant-class actors as streaming cells —
 *          each one may contain a loaded ULevel with its own actor array.
 *          Probe cell-level actors for player positions.
 *
 * Build: aarch64-linux-gnu-gcc -static -O2 -std=c11 heapscan.c -lm -o heapscan
 * Run:   su -c "/data/local/tmp/ojbs/heapscan"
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

typedef struct { bool is_dbl; uint32_t off; double x,y,z; } pos_t;

static int scan_pos(const uint8_t *buf, int len, pos_t *out, int mx, bool filter_str) {
    int n=0;
    for(int off=0;off+24<=len&&n<mx;off+=8){
        double x,y,z;
        memcpy(&x,buf+off,8); memcpy(&y,buf+off+8,8); memcpy(&z,buf+off+16,8);
        if(!isfinite(x)||!isfinite(y)||!isfinite(z)) continue;
        double m=sqrt(x*x+y*y+z*z);
        int big=(fabs(x)>50)+(fabs(y)>50)+(fabs(z)>50);
        if(m>500&&m<5e6&&big>=2){
            if(filter_str&&looks_like_string(buf,off,len)) continue;
            out[n++]=(pos_t){true,off,x,y,z};
        }
    }
    for(int off=0;off+12<=len&&n<mx;off+=4){
        float fx,fy,fz;
        memcpy(&fx,buf+off,4); memcpy(&fy,buf+off+4,4); memcpy(&fz,buf+off+8,4);
        if(!isfinite(fx)||!isfinite(fy)||!isfinite(fz)) continue;
        float m=sqrtf(fx*fx+fy*fy+fz*fz);
        int big=(fabsf(fx)>50)+(fabsf(fy)>50)+(fabsf(fz)>50);
        if(m>500&&m<5e5&&big>=2){
            if(filter_str&&looks_like_string(buf,off,len)) continue;
            out[n++]=(pos_t){false,off,fx,fy,fz};
        }
    }
    return n;
}

static void hexline(FILE *f, const uint8_t *b, int off) {
    fprintf(f,"  +%03x: ",off);
    for(int i=0;i<32;i++){fprintf(f,"%02x",b[off+i]);if(i%8==7)fprintf(f," ");}
    fprintf(f,"\n");
}

typedef struct { uint64_t vt; int count; int first; } grp_t;

static reg_t *g_mp; static int g_nmp;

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

/* Probe actors in a TArray, diff for movement. Returns movers. */
static int probe_array(const char *label, uint64_t arr_data, uint32_t arr_cnt,
                       int diff_sec)
{
    uint32_t cnt=arr_cnt;
    if(cnt>MAX_ACTORS) cnt=MAX_ACTORS;

    uint64_t *actors=calloc(cnt,8);
    uint64_t *vtabs=calloc(cnt,8);
    mr(arr_data,actors,cnt*8);

    int valid=0,null_ct=0;
    for(uint32_t i=0;i<cnt;i++){
        if(!pp(actors[i])){null_ct++;vtabs[i]=0;continue;}
        uint64_t vt=0;
        if(rp(actors[i],&vt)&&in_mp(vt,g_mp,g_nmp)){
            vtabs[i]=vt; valid++;
        } else {vtabs[i]=0;null_ct++;}
    }

    fprintf(stderr,"  [%s] valid=%d null=%d\n",label,valid,null_ct);
    fprintf(g_det,"\n=== SOURCE: %s ===\nvalid=%d null=%d\n",label,valid,null_ct);

    grp_t *groups=calloc(MAX_GROUPS,sizeof(grp_t));
    int ngroups=0;
    for(uint32_t i=0;i<cnt;i++){
        if(!vtabs[i]) continue;
        int f=-1;
        for(int g=0;g<ngroups;g++)
            if(groups[g].vt==vtabs[i]){f=g;break;}
        if(f>=0) groups[f].count++;
        else if(ngroups<MAX_GROUPS){
            groups[ngroups]=(grp_t){vtabs[i],1,(int)i};
            ngroups++;
        }
    }
    for(int i=0;i<ngroups-1;i++)
        for(int j=i+1;j<ngroups;j++)
            if(groups[j].count>groups[i].count){
                grp_t t=groups[i]; groups[i]=groups[j]; groups[j]=t;
            }

    fprintf(g_det,"Groups: %d\n",ngroups);
    for(int g=0;g<ngroups&&g<30;g++)
        fprintf(g_det,"  G%d: vt=0x%llx cnt=%d\n",g,
                (unsigned long long)groups[g].vt,groups[g].count);

    #define ABUF_SZ 0x300
    #define SBUF_SZ 0x400
    #define MAX_SUBS 15

    typedef struct {
        int grp; uint64_t actor;
        int direct_hits; pos_t direct[20];
        int nsubs;
        struct { uint64_t addr; int aoff; int nhits; pos_t hits[10]; } subs[MAX_SUBS];
    } probe_t;

    int max_probes=valid>500?500:valid;
    probe_t *probes=calloc(max_probes,sizeof(probe_t));
    int nprobes=0;
    int groups_with_pos=0;

    for(int g=0;g<ngroups&&g<60;g++){
        int gpos=0,probed=0;
        for(uint32_t i=0;i<cnt&&probed<PROBE_PER_GRP&&nprobes<max_probes;i++){
            if(vtabs[i]!=groups[g].vt) continue;
            probed++;
            probe_t *pr=&probes[nprobes];
            pr->grp=g; pr->actor=actors[i];

            uint8_t abuf[ABUF_SZ];
            if(!mr(actors[i],abuf,ABUF_SZ)) continue;
            pr->direct_hits=scan_pos(abuf,ABUF_SZ,pr->direct,20,true);

            pr->nsubs=0;
            for(int off=0x80;off+8<=ABUF_SZ&&pr->nsubs<MAX_SUBS;off+=8){
                uint64_t sub; memcpy(&sub,abuf+off,8);
                if(!pp(sub)||in_mp(sub,g_mp,g_nmp)||sub==actors[i]) continue;
                bool dup=false;
                for(int s=0;s<pr->nsubs;s++) if(pr->subs[s].addr==sub){dup=true;break;}
                if(dup) continue;
                uint8_t sbuf[SBUF_SZ];
                if(!mr(sub,sbuf,SBUF_SZ)) continue;
                pos_t shits[10];
                int sn=scan_pos(sbuf,SBUF_SZ,shits,10,true);
                if(sn>0){
                    int si=pr->nsubs++;
                    pr->subs[si].addr=sub;
                    pr->subs[si].aoff=off;
                    pr->subs[si].nhits=sn;
                    memcpy(pr->subs[si].hits,shits,sn*sizeof(pos_t));
                }
            }
            if(pr->direct_hits>0||pr->nsubs>0) gpos++;
            nprobes++;
        }
        if(gpos>0) groups_with_pos++;
    }

    fprintf(stderr,"  [%s] groups=%d pos=%d probed=%d\n",
            label,ngroups,groups_with_pos,nprobes);

    fprintf(stderr,"  [%s] diffing (%ds)...\n",label,diff_sec);
    sleep(diff_sec);

    int movers=0;
    for(int p=0;p<nprobes;p++){
        probe_t *pr=&probes[p];
        if(pr->direct_hits==0&&pr->nsubs==0) continue;
        bool moved=false;

        if(pr->direct_hits>0){
            uint8_t abuf[ABUF_SZ];
            if(mr(pr->actor,abuf,ABUF_SZ)){
                for(int h=0;h<pr->direct_hits;h++){
                    pos_t *op=&pr->direct[h];
                    double nx,ny,nz;
                    if(op->is_dbl){
                        memcpy(&nx,abuf+op->off,8);
                        memcpy(&ny,abuf+op->off+8,8);
                        memcpy(&nz,abuf+op->off+16,8);
                    } else {
                        float fx,fy,fz;
                        memcpy(&fx,abuf+op->off,4);
                        memcpy(&fy,abuf+op->off+4,4);
                        memcpy(&fz,abuf+op->off+8,4);
                        nx=fx;ny=fy;nz=fz;
                    }
                    if(!isfinite(nx)||!isfinite(ny)||!isfinite(nz)) continue;
                    double d=fabs(nx-op->x)+fabs(ny-op->y)+fabs(nz-op->z);
                    if(d>1.0&&fabs(nx)>0.1&&fabs(ny)>0.1){
                        moved=true;
                        fprintf(g_det,"MOVED direct G%d actor=0x%llx +0x%x: "
                                "(%.1f,%.1f,%.1f)->(%.1f,%.1f,%.1f) d=%.1f\n",
                                pr->grp,(unsigned long long)pr->actor,op->off,
                                op->x,op->y,op->z,nx,ny,nz,d);
                    }
                }
            }
        }

        for(int s=0;s<pr->nsubs;s++){
            uint8_t sbuf[SBUF_SZ];
            if(!mr(pr->subs[s].addr,sbuf,SBUF_SZ)) continue;
            for(int h=0;h<pr->subs[s].nhits;h++){
                pos_t *op=&pr->subs[s].hits[h];
                double nx,ny,nz;
                if(op->is_dbl){
                    memcpy(&nx,sbuf+op->off,8);
                    memcpy(&ny,sbuf+op->off+8,8);
                    memcpy(&nz,sbuf+op->off+16,8);
                } else {
                    float fx,fy,fz;
                    memcpy(&fx,sbuf+op->off,4);
                    memcpy(&fy,sbuf+op->off+4,4);
                    memcpy(&fz,sbuf+op->off+8,4);
                    nx=fx;ny=fy;nz=fz;
                }
                if(!isfinite(nx)||!isfinite(ny)||!isfinite(nz)) continue;
                double d=fabs(nx-op->x)+fabs(ny-op->y)+fabs(nz-op->z);
                if(d>1.0&&fabs(nx)>0.1&&fabs(ny)>0.1){
                    moved=true;
                    fprintf(g_det,"MOVED sub G%d actor=0x%llx sub=0x%llx(+0x%x) +0x%x: "
                            "(%.1f,%.1f,%.1f)->(%.1f,%.1f,%.1f) d=%.1f\n",
                            pr->grp,(unsigned long long)pr->actor,
                            (unsigned long long)pr->subs[s].addr,pr->subs[s].aoff,
                            op->off,op->x,op->y,op->z,nx,ny,nz,d);
                }
            }
        }

        if(moved){
            movers++;
            fprintf(stderr,"  *** MOVER: G%d actor=0x%llx vt=0x%llx (cnt=%d)\n",
                    pr->grp,(unsigned long long)pr->actor,
                    (unsigned long long)groups[pr->grp].vt,groups[pr->grp].count);
        }
    }

    fprintf(stderr,"  [%s] MOVERS: %d\n",label,movers);
    fprintf(g_det,"MOVERS: %d\n",movers);
    free(actors);free(vtabs);free(groups);free(probes);
    return movers;
}

/* ========== main ========== */
int main(void)
{
    fprintf(stderr,"=== ojbs heapscan v6e — cell follow ===\n\n");
    fprintf(stderr,"DEVI ESSERE IN PARTITA e MUOVERTI TANTO!\n");
    fprintf(stderr,"Corri, salta, gira la visuale — NON stare fermo!\n");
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
    fprintf(g_det,"=== heapscan v6e cell follow ===\nPID:%d\n\n",g_pid);

    /* ---- chain walk ---- */
    uint64_t world=0; rp(mb+GWORLD_RVA,&world);
    if(!world){fprintf(stderr,"[!] GWorld NULL — sei in partita?\n");fclose(g_det);return 1;}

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

    /* ---- find PersistentLevel ---- */
    uint8_t world_buf[0x800];
    if(!mr(world,world_buf,0x800)){
        fprintf(stderr,"[!] can't read UWorld\n");fclose(g_det);return 1;
    }

    uint64_t pl=0;
    uint8_t pl_buf[0x600];
    {
        typedef struct { uint64_t addr; uint32_t wo; int best_div; } plc_t;
        plc_t plc[20]; int nplc=0;
        uint8_t (*plc_bufs)[0x600]=calloc(20,0x600);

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
                memcpy(plc_bufs[nplc],lbuf,0x600);
                fprintf(stderr,"  PL candidate: world+0x%x div=%d\n",wo,bdiv);
                fprintf(g_det,"  PL candidate: world+0x%x (0x%llx) div=%d\n",
                        wo,(unsigned long long)cand,bdiv);
                nplc++;
            }
        }
        int bp=-1;
        for(int i=0;i<nplc;i++)
            if(bp<0||plc[i].best_div>plc[bp].best_div) bp=i;
        if(bp>=0){
            pl=plc[bp].addr;
            memcpy(pl_buf,plc_bufs[bp],0x600);
            fprintf(stderr,"PL=0x%llx (world+0x%x) div=%d\n",
                    (unsigned long long)pl,plc[bp].wo,plc[bp].best_div);
            fprintf(g_det,"PL=0x%llx (world+0x%x) div=%d\n",
                    (unsigned long long)pl,plc[bp].wo,plc[bp].best_div);
        }
        free(plc_bufs);
    }
    if(!pl){fprintf(stderr,"[!] PL non trovato\n");fclose(g_det);return 1;}

    /* ---- Phase 1: Find best TArray in PL, probe ---- */
    fprintf(stderr,"\n--- Phase 1: PL actor probe ---\n");

    typedef struct { int off; uint64_t data; uint32_t cnt; int div; } tarr_t;
    tarr_t pl_arrs[30]; int npl_arrs=0;

    fprintf(g_det,"\n--- PL TArrays ---\n");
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
        fprintf(g_det,"  PL+0x%x: cnt=%u div=%d\n",ao,cnt,div);
        fprintf(stderr,"  PL+0x%x: cnt=%u div=%d\n",ao,cnt,div);
    }

    int best=-1;
    for(int i=0;i<npl_arrs;i++){
        if(best<0||pl_arrs[i].div>pl_arrs[best].div||
           (pl_arrs[i].div==pl_arrs[best].div&&pl_arrs[i].cnt>pl_arrs[best].cnt))
            best=i;
    }

    int total_movers=0;
    uint64_t dom_vt=0; int dom_cnt=0;

    if(best>=0&&pl_arrs[best].div>=2){
        char label[64];
        snprintf(label,sizeof(label),"PL+0x%x(d=%d)",pl_arrs[best].off,pl_arrs[best].div);
        fprintf(stderr,"\nProbing %s cnt=%u\n",label,pl_arrs[best].cnt);

        /* find dominant vtable before probe_array frees the data */
        {
            uint32_t cnt=pl_arrs[best].cnt;
            if(cnt>500) cnt=500;
            uint64_t *tmp=calloc(cnt,8);
            mr(pl_arrs[best].data,tmp,cnt*8);
            uint64_t vts[200]; int vtc[200]; int nvt=0;
            for(uint32_t i=0;i<cnt;i++){
                if(!pp(tmp[i])) continue;
                uint64_t vt=0;
                if(!rp(tmp[i],&vt)||!in_mp(vt,mpage,nmp)) continue;
                int f=-1;
                for(int v=0;v<nvt;v++) if(vts[v]==vt){f=v;break;}
                if(f>=0) vtc[f]++;
                else if(nvt<200){vts[nvt]=vt;vtc[nvt]=1;nvt++;}
            }
            for(int i=0;i<nvt;i++){
                if(vtc[i]>dom_cnt){dom_cnt=vtc[i];dom_vt=vts[i];}
            }
            free(tmp);
        }
        fprintf(stderr,"Dominant vtable: 0x%llx (cnt=%d)\n",
                (unsigned long long)dom_vt,dom_cnt);
        fprintf(g_det,"Dominant vtable: 0x%llx cnt=%d\n\n",
                (unsigned long long)dom_vt,dom_cnt);

        total_movers+=probe_array(label,pl_arrs[best].data,pl_arrs[best].cnt,5);
    }

    /* ==== Phase 2: Follow dominant-class actors as streaming cells ==== */
    fprintf(stderr,"\n\n=== Phase 2: Streaming cell follow ===\n");
    fprintf(g_det,"\n\n=== PHASE 2: STREAMING CELL FOLLOW ===\n");

    if(!dom_vt||dom_cnt<10){
        fprintf(stderr,"  No dominant class to follow (vt=0x%llx cnt=%d)\n",
                (unsigned long long)dom_vt,dom_cnt);
        goto done;
    }

    /* re-read the PL actor array to get G0 actors */
    uint32_t pl_cnt=pl_arrs[best].cnt;
    if(pl_cnt>MAX_ACTORS) pl_cnt=MAX_ACTORS;
    uint64_t *pl_actors=calloc(pl_cnt,8);
    mr(pl_arrs[best].data,pl_actors,pl_cnt*8);

    /* collect G0 (dominant vtable) actors */
    uint64_t g0_list[100]; int ng0=0;
    for(uint32_t i=0;i<pl_cnt&&ng0<100;i++){
        if(!pp(pl_actors[i])) continue;
        uint64_t vt=0;
        if(!rp(pl_actors[i],&vt)) continue;
        if(vt==dom_vt) g0_list[ng0++]=pl_actors[i];
    }
    free(pl_actors);

    fprintf(stderr,"G0 actors collected: %d\n",ng0);
    fprintf(g_det,"G0 actors: %d (vt=0x%llx)\n\n",ng0,(unsigned long long)dom_vt);

    /* For each G0 actor, follow pointers looking for loaded ULevel objects.
       A ULevel has TArrays of actor pointers. We scan the G0 actor's data
       for pointers, then check each pointed object for TArray signatures. */

    int cells_found=0;

    /* first, dump one G0 actor for analysis */
    if(ng0>0){
        uint8_t g0buf[0x600];
        if(mr(g0_list[0],g0buf,0x600)){
            fprintf(g_det,"--- G0 actor[0] hex (0x%llx) ---\n",(unsigned long long)g0_list[0]);
            for(int r=0;r<0x600/32;r++) hexline(g_det,g0buf,r*32);
            fprintf(g_det,"\n--- G0 actor[0] pointer survey ---\n");
            for(int off=0;off+8<=0x600;off+=8){
                uint64_t v; memcpy(&v,g0buf+off,8);
                if(!pp(v)) continue;
                uint64_t vt=0;
                bool rok=rp(v,&vt);
                bool mod=rok&&in_mp(vt,mpage,nmp);
                fprintf(g_det,"  +0x%03x: 0x%llx %s\n",off,(unsigned long long)v,
                        mod?"mod":(rok?"heap":"fail"));
            }
            fprintf(g_det,"\n");
        }
    }

    /* For up to 15 G0 actors, follow every pointer field.
       For each pointed-to object, read 0x600 bytes and scan for TArrays
       of pointer data with diversity >= 3. */
    fprintf(stderr,"Following G0 pointers to find cell levels...\n");

    for(int gi=0;gi<ng0&&gi<15&&cells_found<5;gi++){
        uint8_t abuf[0x600];
        if(!mr(g0_list[gi],abuf,0x600)) continue;

        for(int off=0x20;off+8<=0x600;off+=8){
            uint64_t ptr; memcpy(&ptr,abuf+off,8);
            if(!pp(ptr)||ptr==g0_list[gi]) continue;

            /* skip if ptr is in module pages (vtable/CDO, not a level) */
            if(in_mp(ptr,mpage,nmp)) continue;

            /* read the target object */
            uint8_t tbuf[0x600];
            if(!mr(ptr,tbuf,0x600)) continue;

            /* scan for TArrays in this object */
            for(int tao=0;tao+16<=0x600;tao+=8){
                uint64_t dptr; uint32_t tcnt,tcap;
                memcpy(&dptr,tbuf+tao,8);
                memcpy(&tcnt,tbuf+tao+8,4);
                memcpy(&tcap,tbuf+tao+12,4);
                if(!pp(dptr)||tcnt<20||tcnt>50000||tcap<tcnt||tcap>100000) continue;

                uint64_t elems[5];
                if(!mr(dptr,elems,40)) continue;
                int v=0; for(int j=0;j<5;j++) if(pp(elems[j])) v++;
                if(v<3) continue;

                int div=score_diversity(dptr,tcnt);
                if(div<3) continue;

                /* found a level with diverse actors */
                fprintf(stderr,"  CELL: G0[%d]+0x%x->0x%llx+0x%x cnt=%u div=%d\n",
                        gi,off,(unsigned long long)ptr,tao,tcnt,div);
                fprintf(g_det,"CELL: G0[%d] actor=0x%llx +0x%x->0x%llx +0x%x cnt=%u div=%d\n",
                        gi,(unsigned long long)g0_list[gi],off,
                        (unsigned long long)ptr,tao,tcnt,div);

                char label[80];
                snprintf(label,sizeof(label),"cell%d(G0[%d]+0x%x->+0x%x,d=%d)",
                         cells_found,gi,off,tao,div);

                total_movers+=probe_array(label,dptr,tcnt,5);
                cells_found++;
                goto next_g0;
            }
        }
        next_g0:;
    }

    fprintf(stderr,"\nCells found: %d\n",cells_found);
    fprintf(g_det,"\nCells found: %d\n",cells_found);

    /* ==== Phase 3: If no cells found, try deeper — G0 actor sub-pointers ==== */
    if(cells_found==0){
        fprintf(stderr,"\n--- Phase 3: Deeper cell search (2-hop) ---\n");
        fprintf(g_det,"\n=== PHASE 3: 2-HOP CELL SEARCH ===\n");

        for(int gi=0;gi<ng0&&gi<5&&cells_found<3;gi++){
            uint8_t abuf[0x600];
            if(!mr(g0_list[gi],abuf,0x600)) continue;

            for(int off=0x20;off+8<=0x600;off+=8){
                uint64_t ptr; memcpy(&ptr,abuf+off,8);
                if(!pp(ptr)||ptr==g0_list[gi]||in_mp(ptr,mpage,nmp)) continue;

                /* read hop-1 object */
                uint8_t h1[0x400];
                if(!mr(ptr,h1,0x400)) continue;

                /* follow pointers from hop-1 */
                for(int h1o=0;h1o+8<=0x400;h1o+=8){
                    uint64_t p2; memcpy(&p2,h1+h1o,8);
                    if(!pp(p2)||p2==ptr||p2==g0_list[gi]||in_mp(p2,mpage,nmp)) continue;

                    uint8_t h2[0x600];
                    if(!mr(p2,h2,0x600)) continue;

                    for(int tao=0;tao+16<=0x600;tao+=8){
                        uint64_t dptr; uint32_t tcnt,tcap;
                        memcpy(&dptr,h2+tao,8);
                        memcpy(&tcnt,h2+tao+8,4);
                        memcpy(&tcap,h2+tao+12,4);
                        if(!pp(dptr)||tcnt<20||tcnt>50000||tcap<tcnt||tcap>100000) continue;

                        uint64_t elems[3];
                        if(!mr(dptr,elems,24)) continue;
                        int v=0; for(int j=0;j<3;j++) if(pp(elems[j])) v++;
                        if(v<2) continue;

                        int div=score_diversity(dptr,tcnt);
                        if(div<3) continue;

                        fprintf(stderr,"  CELL(2hop): G0[%d]+0x%x->+0x%x->0x%llx+0x%x cnt=%u div=%d\n",
                                gi,off,h1o,(unsigned long long)p2,tao,tcnt,div);
                        fprintf(g_det,"CELL(2hop): G0[%d]+0x%x->+0x%x->0x%llx +0x%x cnt=%u div=%d\n",
                                gi,off,h1o,(unsigned long long)p2,tao,tcnt,div);

                        char label[80];
                        snprintf(label,sizeof(label),"cell2h_%d(d=%d)",cells_found,div);
                        total_movers+=probe_array(label,dptr,tcnt,5);
                        cells_found++;
                        goto next_g0_p3;
                    }
                }
            }
            next_g0_p3:;
        }

        fprintf(stderr,"Cells found (phase 3): %d\n",cells_found);
    }

    done:
    fprintf(stderr,"\n=============================\n");
    fprintf(stderr,"=== RISULTATO ===\n");
    fprintf(stderr,"TOTAL MOVERS: %d\n",total_movers);
    fprintf(stderr,"Cells found: %d\n",cells_found);
    fprintf(stderr,"=============================\n");
    fprintf(stderr,"Dettagli: %s\n",DETAIL_PATH);
    fprintf(stderr,"Per mandare:\n");
    fprintf(stderr,"  cat %s\n",DETAIL_PATH);
    fprintf(stderr,"=============================\n");

    fprintf(g_det,"\n--- SUMMARY ---\n");
    fprintf(g_det,"total_movers=%d cells=%d\n",total_movers,cells_found);

    fclose(g_det);
    return 0;
}
