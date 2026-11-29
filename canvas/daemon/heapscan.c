/*
 * ojbs heapscan v6c — actor list probe (vtable diversity)
 *
 * Discovers PersistentLevel actor array from UWorld,
 * scores TArray candidates by vtable class diversity,
 * probes each class for position data via sub-object chain,
 * diffs for movement to identify player pawns.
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
#define TOP_PROBE     30
#define PROBE_N       3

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

/* ========== main ========== */
int main(void)
{
    fprintf(stderr,"=== ojbs heapscan v6c — vtable diversity ===\n\n");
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

    g_det=fopen(DETAIL_PATH,"w");
    if(!g_det){fprintf(stderr,"[!] no file\n");return 1;}
    fprintf(g_det,"=== heapscan v6c vtable diversity ===\nPID:%d\n\n",g_pid);

    /* ---- chain walk ---- */
    uint64_t world=0; rp(mb+GWORLD_RVA,&world);
    if(!world){fprintf(stderr,"[!] GWorld NULL — sei in partita?\n");fclose(g_det);return 1;}

    uint64_t gi=0; rp(world+0x170,&gi);
    uint64_t lpd=0; if(gi) rp(gi+0x168,&lpd);
    uint64_t lp0=0; if(lpd) rp(lpd,&lp0);
    uint64_t pc=0;  if(lp0) rp(lp0+0x20,&pc);
    uint64_t pcm=0; if(pc) rp(pc+0x338,&pcm);
    if(pcm&&pp(pcm)){float f=0;rf(pcm+0x15B0,&f);if(f<30||f>150)pcm=0;}

    float yaw0=0; if(pc) rf(pc+0x320,&yaw0);

    fprintf(stderr,"world=0x%llx pc=0x%llx pcm=0x%llx yaw=%.1f\n",
            (unsigned long long)world,(unsigned long long)pc,
            (unsigned long long)pcm,yaw0);
    fprintf(g_det,"world=0x%llx pc=0x%llx pcm=0x%llx\n\n",
            (unsigned long long)world,(unsigned long long)pc,(unsigned long long)pcm);

    /* ---- find PL + actor TArray ---- */
    fprintf(stderr,"\n--- Finding actor array ---\n");

    uint8_t world_buf[0x800];
    if(!mr(world,world_buf,0x800)){
        fprintf(stderr,"[!] can't read UWorld\n");fclose(g_det);return 1;
    }
    fprintf(g_det,"--- UWorld hex (0x200) ---\n");
    for(int r=0;r<0x200/32;r++) hexline(g_det,world_buf,r*32);
    fprintf(g_det,"\n");

    uint64_t best_pl=0;
    int best_arr_off=-1;
    uint32_t best_arr_cnt=0;
    uint8_t best_pl_buf[0x600];
    int best_world_off=0;
    int candidates=0;

    /* METHOD 1: UWorld -> pointer -> object with large TArray */
    for(uint32_t wo=0;wo+8<=0x600;wo+=8){
        uint64_t cand;
        memcpy(&cand,world_buf+wo,8);
        if(!pp(cand)) continue;

        uint8_t lbuf[0x600];
        if(!mr(cand,lbuf,0x600)) continue;

        for(int ao=0;ao+16<=0x600;ao+=8){
            uint64_t dptr; uint32_t cnt,cap;
            memcpy(&dptr,lbuf+ao,8);
            memcpy(&cnt,lbuf+ao+8,4);
            memcpy(&cap,lbuf+ao+12,4);
            if(!pp(dptr)||cnt<10||cnt>50000||cap<cnt||cap>100000) continue;

            uint64_t elems[5];
            if(!mr(dptr,elems,40)) continue;
            int valid=0;
            for(int j=0;j<5;j++) if(pp(elems[j])) valid++;
            if(valid<3) continue;

            candidates++;
            fprintf(g_det,"  M1: world+0x%x->0x%llx arr+0x%x cnt=%u cap=%u valid=%d/5\n",
                    wo,(unsigned long long)cand,ao,cnt,cap,valid);

            if(cnt>best_arr_cnt){
                best_pl=cand; best_arr_off=ao; best_arr_cnt=cnt;
                best_world_off=wo;
                memcpy(best_pl_buf,lbuf,0x600);
            }
        }
    }

    /* METHOD 2: UWorld -> TArray<ULevel*> -> Levels[0] -> actor array */
    if(!best_pl){
        fprintf(g_det,"\n  M1 failed, trying M2 (Levels TArray)...\n");
        for(uint32_t wo=0;wo+16<=0x600;wo+=8){
            uint64_t dptr; uint32_t cnt,cap;
            memcpy(&dptr,world_buf+wo,8);
            memcpy(&cnt,world_buf+wo+8,4);
            memcpy(&cap,world_buf+wo+12,4);
            if(!pp(dptr)||cnt<1||cnt>200||cap<cnt||cap>500) continue;

            uint64_t lev0=0;
            if(!rp(dptr,&lev0)||!pp(lev0)) continue;

            uint8_t lbuf[0x600];
            if(!mr(lev0,lbuf,0x600)) continue;

            for(int ao=0;ao+16<=0x600;ao+=8){
                uint64_t ad; uint32_t ac,acap;
                memcpy(&ad,lbuf+ao,8);
                memcpy(&ac,lbuf+ao+8,4);
                memcpy(&acap,lbuf+ao+12,4);
                if(!pp(ad)||ac<10||ac>50000||acap<ac||acap>100000) continue;

                uint64_t elems[5];
                if(!mr(ad,elems,40)) continue;
                int valid=0;
                for(int j=0;j<5;j++) if(pp(elems[j])) valid++;
                if(valid<3) continue;

                candidates++;
                fprintf(g_det,"  M2: world+0x%x->levels[0]=0x%llx arr+0x%x cnt=%u\n",
                        wo,(unsigned long long)lev0,ao,ac);

                if(ac>best_arr_cnt){
                    best_pl=lev0; best_arr_off=ao; best_arr_cnt=ac;
                    best_world_off=wo;
                    memcpy(best_pl_buf,lbuf,0x600);
                }
            }
        }
    }

    /* METHOD 3: scan UWorld pointers for ANY readable object, dump stats */
    if(!best_pl){
        fprintf(g_det,"\n  M2 failed. UWorld pointer survey:\n");
        for(uint32_t wo=0;wo+8<=0x400;wo+=8){
            uint64_t v;
            memcpy(&v,world_buf+wo,8);
            if(!pp(v)) continue;
            uint64_t vt=0;
            bool rok=rp(v,&vt);
            bool mod=rok&&in_mp(vt,mpage,nmp);
            fprintf(g_det,"  +0x%03x: 0x%llx read=%d modvt=%d\n",
                    wo,(unsigned long long)v,rok,mod);
        }
        fprintf(stderr,"[!] actor array non trovato — dettagli nel file\n");
        fprintf(g_det,"\n[!] no actor array found after M1+M2+survey\n");
        fclose(g_det); return 1;
    }

    /* ---- re-score ALL TArrays in PL by vtable diversity ---- */
    fprintf(stderr,"Scoring TArrays by vtable diversity...\n");
    fprintf(g_det,"\n--- TARRAY DIVERSITY SCORING ---\n");
    {
        typedef struct { int off; uint64_t data; uint32_t cnt; int valid; int unique; } tc_t;
        tc_t tc[50]; int ntc=0;

        for(int ao=0;ao+16<=0x600&&ntc<50;ao+=8){
            uint64_t dptr; uint32_t cnt,cap;
            memcpy(&dptr,best_pl_buf+ao,8);
            memcpy(&cnt,best_pl_buf+ao+8,4);
            memcpy(&cap,best_pl_buf+ao+12,4);
            if(!pp(dptr)||cnt<10||cnt>50000||cap<cnt||cap>100000) continue;

            uint64_t elems[5];
            if(!mr(dptr,elems,40)) continue;
            int ve=0;
            for(int j=0;j<5;j++) if(pp(elems[j])) ve++;
            if(ve<3) continue;

            int sn=cnt>200?200:(int)cnt;
            uint64_t *sp=calloc(sn,8);
            if(!mr(dptr,sp,sn*8)){free(sp);continue;}

            int nv=0;
            uint64_t uv[100]; int nuv=0;
            for(int i=0;i<sn;i++){
                if(!pp(sp[i])) continue;
                uint64_t vt=0;
                if(!rp(sp[i],&vt)||!in_mp(vt,mpage,nmp)) continue;
                nv++;
                bool dup=false;
                for(int v=0;v<nuv;v++) if(uv[v]==vt){dup=true;break;}
                if(!dup&&nuv<100) uv[nuv++]=vt;
            }
            free(sp);

            if(nv>=3){
                tc[ntc++]=(tc_t){ao,dptr,cnt,nv,nuv};
                fprintf(g_det,"  PL+0x%x: cnt=%u valid=%d unique_vt=%d\n",ao,cnt,nv,nuv);
                fprintf(stderr,"  PL+0x%x: cnt=%u valid=%d unique_vt=%d\n",ao,cnt,nv,nuv);
            }
        }

        if(ntc>0){
            int bi=0;
            for(int i=1;i<ntc;i++){
                if(tc[i].unique>tc[bi].unique||
                   (tc[i].unique==tc[bi].unique&&tc[i].valid>tc[bi].valid))
                    bi=i;
            }
            best_arr_off=tc[bi].off;
            best_arr_cnt=tc[bi].cnt;
            fprintf(stderr,"Selected: PL+0x%x cnt=%u (%d valid, %d unique vtables)\n",
                    best_arr_off,best_arr_cnt,tc[bi].valid,tc[bi].unique);
            fprintf(g_det,"SELECTED: PL+0x%x cnt=%u valid=%d unique=%d\n\n",
                    best_arr_off,best_arr_cnt,tc[bi].valid,tc[bi].unique);
        }
    }

    uint64_t arr_data;
    memcpy(&arr_data,best_pl_buf+best_arr_off,8);
    uint32_t arr_count=best_arr_cnt;
    if(arr_count>MAX_ACTORS) arr_count=MAX_ACTORS;

    fprintf(stderr,"PL=0x%llx (world+0x%x) arr_off=+0x%x count=%u candidates=%d\n",
            (unsigned long long)best_pl,best_world_off,best_arr_off,arr_count,candidates);
    fprintf(g_det,"PL=0x%llx (world+0x%x) arr_off=+0x%x count=%u arr_data=0x%llx\n\n",
            (unsigned long long)best_pl,best_world_off,best_arr_off,arr_count,(unsigned long long)arr_data);

    /* ---- read actors + vtables ---- */
    fprintf(stderr,"Reading %u actors...\n",arr_count);
    uint64_t *actors=calloc(arr_count,8);
    uint64_t *vtabs=calloc(arr_count,8);

    mr(arr_data,actors,arr_count*8);

    int valid_act=0, null_act=0;
    for(uint32_t i=0;i<arr_count;i++){
        if(!pp(actors[i])){null_act++;vtabs[i]=0;continue;}
        uint64_t vt=0;
        if(rp(actors[i],&vt)&&in_mp(vt,mpage,nmp)){
            vtabs[i]=vt; valid_act++;
        } else { vtabs[i]=0; null_act++; }
    }
    fprintf(stderr,"Valid actors: %d / %u (null/bad: %d)\n",valid_act,arr_count,null_act);
    fprintf(g_det,"valid=%d null=%d\n\n",valid_act,null_act);

    /* ---- group by vtable ---- */
    grp_t *groups=calloc(MAX_GROUPS,sizeof(grp_t));
    int ngroups=0;

    for(uint32_t i=0;i<arr_count;i++){
        if(!vtabs[i]) continue;
        int found=-1;
        for(int g=0;g<ngroups;g++)
            if(groups[g].vt==vtabs[i]){found=g;break;}
        if(found>=0){ groups[found].count++; }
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

    fprintf(stderr,"\n--- Top vtable groups ---\n");
    fprintf(g_det,"--- VTABLE GROUPS (top 30) ---\n");
    for(int g=0;g<ngroups&&g<30;g++){
        fprintf(stderr,"  G%d: vt=0x%llx count=%d\n",
                g,(unsigned long long)groups[g].vt,groups[g].count);
        fprintf(g_det,"G%d: vt=0x%llx count=%d first_idx=%d\n",
                g,(unsigned long long)groups[g].vt,groups[g].count,groups[g].first);
    }

    /* ---- probe groups for positions ---- */
    fprintf(stderr,"\n--- Probing for positions ---\n");
    fprintf(g_det,"\n--- POSITION PROBE ---\n");

    #define ABUF_SZ  0x300
    #define SBUF_SZ  0x200
    #define MAX_SUBS 15

    typedef struct {
        int grp;
        uint64_t actor;
        int direct_hits;
        pos_t direct[20];
        int nsubs;
        struct { uint64_t addr; int aoff; int nhits; pos_t hits[10]; } subs[MAX_SUBS];
    } probe_t;

    probe_t *probes=calloc(TOP_PROBE*PROBE_N,sizeof(probe_t));
    int nprobes=0;
    int groups_with_pos=0;

    for(int g=0;g<ngroups&&g<TOP_PROBE;g++){
        int gpos=0;
        int probed=0;
        for(uint32_t i=0;i<arr_count&&probed<PROBE_N;i++){
            if(vtabs[i]!=groups[g].vt) continue;
            probed++;

            probe_t *pr=&probes[nprobes];
            pr->grp=g;
            pr->actor=actors[i];

            uint8_t abuf[ABUF_SZ];
            if(!mr(actors[i],abuf,ABUF_SZ)) continue;

            pr->direct_hits=scan_pos(abuf,ABUF_SZ,pr->direct,20,true);

            pr->nsubs=0;
            for(int off=0x80;off+8<=ABUF_SZ&&pr->nsubs<MAX_SUBS;off+=8){
                uint64_t sub;
                memcpy(&sub,abuf+off,8);
                if(!pp(sub)||in_mp(sub,mpage,nmp)||sub==actors[i]) continue;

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
        if(gpos>0){
            groups_with_pos++;
            fprintf(stderr,"  G%d (cnt=%d): %d/%d actors have positions\n",
                    g,groups[g].count,gpos,probed);
            fprintf(g_det,"\nG%d vt=0x%llx cnt=%d pos_actors=%d/%d\n",
                    g,(unsigned long long)groups[g].vt,groups[g].count,gpos,probed);

            for(int p=nprobes-probed;p<nprobes;p++){
                probe_t *pr=&probes[p];
                if(pr->direct_hits==0&&pr->nsubs==0) continue;
                fprintf(g_det,"  actor 0x%llx:\n",(unsigned long long)pr->actor);
                for(int h=0;h<pr->direct_hits;h++)
                    fprintf(g_det,"    direct +0x%x %s(%.1f,%.1f,%.1f)\n",
                            pr->direct[h].off,pr->direct[h].is_dbl?"dbl":"flt",
                            pr->direct[h].x,pr->direct[h].y,pr->direct[h].z);
                for(int s=0;s<pr->nsubs;s++){
                    fprintf(g_det,"    sub 0x%llx (actor+0x%x):\n",
                            (unsigned long long)pr->subs[s].addr,pr->subs[s].aoff);
                    for(int h=0;h<pr->subs[s].nhits;h++)
                        fprintf(g_det,"      +0x%x %s(%.1f,%.1f,%.1f)\n",
                                pr->subs[s].hits[h].off,
                                pr->subs[s].hits[h].is_dbl?"dbl":"flt",
                                pr->subs[s].hits[h].x,pr->subs[s].hits[h].y,
                                pr->subs[s].hits[h].z);
                }
            }
        }
    }

    fprintf(stderr,"\nGroups with positions: %d\n",groups_with_pos);

    /* ---- diff for movement (3 sec) ---- */
    fprintf(stderr,"\n--- Diff (3 sec) — MUOVITI! ---\n");
    fprintf(g_det,"\n--- DIFF ---\n");
    sleep(3);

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
                        nx=fx; ny=fy; nz=fz;
                    }
                    double d=fabs(nx-op->x)+fabs(ny-op->y)+fabs(nz-op->z);
                    if(d>1.0){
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
                    nx=fx; ny=fy; nz=fz;
                }
                double d=fabs(nx-op->x)+fabs(ny-op->y)+fabs(nz-op->z);
                if(d>1.0){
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
            fprintf(stderr,"  *** MOVER: G%d actor=0x%llx (vt=0x%llx, grp_cnt=%d)\n",
                    pr->grp,(unsigned long long)pr->actor,
                    (unsigned long long)groups[pr->grp].vt,groups[pr->grp].count);
        }
    }

    float yaw1=0; if(pc) rf(pc+0x320,&yaw1);
    fprintf(stderr,"\nYaw: %.1f -> %.1f (delta=%.1f)\n",yaw0,yaw1,yaw1-yaw0);

    /* ---- summary ---- */
    fprintf(stderr,"\n=============================\n");
    fprintf(stderr,"=== RISULTATO ===\n");
    fprintf(stderr,"PL actors: %u (valid: %d)\n",arr_count,valid_act);
    fprintf(stderr,"Vtable groups: %d\n",ngroups);
    fprintf(stderr,"Groups with positions: %d\n",groups_with_pos);
    fprintf(stderr,"MOVERS: %d\n",movers);
    fprintf(stderr,"Yaw delta: %.1f\n",fabsf(yaw1-yaw0));
    fprintf(stderr,"=============================\n");
    fprintf(stderr,"Dettagli: %s\n",DETAIL_PATH);
    fprintf(stderr,"Per mandare:\n");
    fprintf(stderr,"  cat %s\n",DETAIL_PATH);
    fprintf(stderr,"=============================\n");

    fprintf(g_det,"\n--- SUMMARY ---\n");
    fprintf(g_det,"actors=%u valid=%d groups=%d pos_groups=%d movers=%d\n",
            arr_count,valid_act,ngroups,groups_with_pos,movers);
    fprintf(g_det,"yaw: %.1f -> %.1f delta=%.1f\n",yaw0,yaw1,yaw1-yaw0);

    free(actors); free(vtabs); free(groups); free(probes);
    fclose(g_det);
    return 0;
}
