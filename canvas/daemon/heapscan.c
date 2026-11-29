/*
 * ojbs heapscan v5 — tight position monitor
 * Reads specific PC-chain targets repeatedly (20x over 3 sec)
 * to find which positions actually MOVE with the player.
 * Also scans PCM for camera position.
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
#define DELAY_SEC     10
#define MAX_MOD_PAGES 512
#define N_SAMPLES     20
#define SAMPLE_MS     150

static pid_t g_pid;
static FILE *g_det;

static bool mr(uint64_t a, void *b, size_t l) {
    struct iovec loc={b,l}, rem={(void*)a,l};
    return process_vm_readv(g_pid,&loc,1,&rem,1,0)==(ssize_t)l;
}
static bool rp(uint64_t a, uint64_t *o) { *o=0; return mr(a,o,8); }
static bool rf(uint64_t a, float *o) { *o=0; return mr(a,o,4); }
static bool pp(uint64_t p) { return p>0x100000ULL && p<0x7fffffffffffULL && (p&0xFFFFFF)!=0; }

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
        if(*base==0||lo<*base) *base=lo;
        if(hi>end) end=hi;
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

static void hexdump_f(uint64_t a, int rows) {
    for(int r=0;r<rows;r++){
        uint8_t b[32]; uint32_t o=r*32;
        if(!mr(a+o,b,32)){fprintf(g_det,"  +%03x: ??\n",o);continue;}
        fprintf(g_det,"  +%03x: ",o);
        for(int i=0;i<32;i++){fprintf(g_det,"%02x",b[i]);if(i%8==7)fprintf(g_det," ");}
        fprintf(g_det,"\n");
    }
}

static void msleep(int ms) {
    struct timespec ts={ms/1000,(ms%1000)*1000000L};
    nanosleep(&ts,NULL);
}

/* scan buffer for float/double position triples, report all to file */
static int scan_positions(const uint8_t *buf, int len, FILE *out,
                          const char *lbl, bool do_flt, bool do_dbl) {
    int found=0;
    if(do_flt){
        for(int off=0;off+12<=len;off+=4){
            float fx,fy,fz;
            memcpy(&fx,buf+off,4); memcpy(&fy,buf+off+4,4); memcpy(&fz,buf+off+8,4);
            if(!isfinite(fx)||!isfinite(fy)||!isfinite(fz)) continue;
            float m=sqrtf(fx*fx+fy*fy+fz*fz);
            int nz=(fabsf(fx)>10)+(fabsf(fy)>10)+(fabsf(fz)>10);
            if(m>1000&&m<5e5&&nz>=2){
                fprintf(out,"  %s+0x%x flt(%.1f,%.1f,%.1f) m=%.0f\n",
                        lbl,off,fx,fy,fz,m);
                found++;
            }
        }
    }
    if(do_dbl){
        for(int off=0;off+24<=len;off+=8){
            double dx,dy,dz;
            memcpy(&dx,buf+off,8); memcpy(&dy,buf+off+8,8); memcpy(&dz,buf+off+16,8);
            if(!isfinite(dx)||!isfinite(dy)||!isfinite(dz)) continue;
            double m=sqrt(dx*dx+dy*dy+dz*dz);
            int nz=(fabs(dx)>10)+(fabs(dy)>10)+(fabs(dz)>10);
            if(m>1000&&m<5e6&&nz>=2){
                fprintf(out,"  %s+0x%x dbl(%.1f,%.1f,%.1f) m=%.0f\n",
                        lbl,off,dx,dy,dz,m);
                found++;
            }
        }
    }
    return found;
}

/* ========== main ========== */
int main(void)
{
    fprintf(stderr,"=== ojbs heap scanner v5 — tight monitor ===\n\n");
    fprintf(stderr,"Apri Fortnite, entra in partita e MUOVITI TANTO!\n");
    fprintf(stderr,"Corri, salta, non stare fermo!\n");
    fprintf(stderr,"Lo scanner parte tra %d secondi...\n\n",DELAY_SEC);
    for(int s=DELAY_SEC;s>0;s--){fprintf(stderr,"\r  %d...  ",s);fflush(stderr);sleep(1);}
    fprintf(stderr,"\r  VIA!    \n\n");

    g_pid=find_pid("com.epicgames.fortnite");
    if(!g_pid){fprintf(stderr,"[!] Fortnite non trovato\n");return 1;}
    fprintf(stderr,"PID: %d\n",g_pid);

    uint64_t mb=0,ms=0;
    if(!find_module(MODULE_NAME,&mb,&ms)){fprintf(stderr,"[!] modulo non trovato\n");return 1;}

    reg_t *mpage=calloc(MAX_MOD_PAGES,sizeof(reg_t));
    int nmp=collect_mod_pages(MODULE_NAME,mpage,MAX_MOD_PAGES);

    g_det=fopen(DETAIL_PATH,"w");
    if(!g_det){fprintf(stderr,"[!] no file\n");return 1;}
    fprintf(g_det,"=== heapscan v5 tight monitor ===\nPID:%d\n\n",g_pid);

    /* ---- CHAIN WALK ---- */
    uint64_t world=0; rp(mb+GWORLD_RVA,&world);
    if(!world){fprintf(stderr,"[!] GWorld NULL\n");fclose(g_det);return 1;}
    uint64_t gi=0; rp(world+0x170,&gi);
    uint64_t lpd=0; rp(gi+0x168,&lpd);
    uint64_t lp0=0; rp(lpd,&lp0);
    uint64_t pc=0; rp(lp0+0x20,&pc);
    uint64_t pcm=0; rp(pc+0x338,&pcm);
    if(pcm&&pp(pcm)){float f=0;rf(pcm+0x15B0,&f);if(f<30||f>150)pcm=0;}else pcm=0;
    if(!pcm){
        for(uint32_t o=0;o<=0x400;o+=8){
            uint64_t c=0;rp(lp0+o,&c);if(!pp(c))continue;
            uint64_t t=0;rp(c+0x338,&t);if(!pp(t))continue;
            float f=0;rf(t+0x15B0,&f);
            if(f>30&&f<150){pc=c;pcm=t;break;}
        }
    }

    fprintf(stderr,"PC=0x%llx PCM=0x%llx\n",(unsigned long long)pc,(unsigned long long)pcm);
    fprintf(g_det,"PC=0x%llx PCM=0x%llx\n\n",(unsigned long long)pc,(unsigned long long)pcm);

    /* ---- RESOLVE TARGETS ---- */
    fprintf(stderr,"\n--- Resolving targets ---\n");

    #define MAX_TGT 8
    typedef struct {
        const char *name;
        uint64_t addr;
        uint32_t roff;  /* read offset */
        uint32_t rlen;  /* read length */
        bool ok;
    } tgt_t;

    tgt_t tgts[MAX_TGT];
    int ntgt=0;

    /* T0: PC+0x88 -> float positions near +0x188 */
    { uint64_t v=0; rp(pc+0x88,&v);
      if(pp(v)&&!in_mp(v,mpage,nmp)){
        tgts[ntgt]=(tgt_t){"PC+0x88",v,0x0,0x600,true}; ntgt++;
        fprintf(stderr,"  T0: PC+0x88 -> 0x%llx\n",(unsigned long long)v);
      } else fprintf(stderr,"  T0: PC+0x88 unreadable\n");
    }

    /* T1: PC+0x488 -> double positions near +0x250 */
    { uint64_t v=0; rp(pc+0x488,&v);
      if(pp(v)&&!in_mp(v,mpage,nmp)){
        tgts[ntgt]=(tgt_t){"PC+0x488",v,0x0,0x800,true}; ntgt++;
        fprintf(stderr,"  T1: PC+0x488 -> 0x%llx\n",(unsigned long long)v);
      } else fprintf(stderr,"  T1: PC+0x488 unreadable\n");
    }

    /* T2: PC+0x8d0 -> sub+0x80 -> float near +0x134 */
    { uint64_t v=0,s=0; rp(pc+0x8d0,&v);
      if(pp(v)&&!in_mp(v,mpage,nmp)){ rp(v+0x80,&s);
        if(pp(s)&&!in_mp(s,mpage,nmp)){
          tgts[ntgt]=(tgt_t){"PC+0x8d0->+0x80",s,0x0,0x400,true}; ntgt++;
          fprintf(stderr,"  T2: PC+0x8d0->+0x80 -> 0x%llx\n",(unsigned long long)s);
        } else fprintf(stderr,"  T2: sub unreadable\n");
      } else fprintf(stderr,"  T2: PC+0x8d0 unreadable\n");
    }

    /* T3: PC+0x8e0 -> float near +0xa4 */
    { uint64_t v=0; rp(pc+0x8e0,&v);
      if(pp(v)&&!in_mp(v,mpage,nmp)){
        tgts[ntgt]=(tgt_t){"PC+0x8e0",v,0x0,0x600,true}; ntgt++;
        fprintf(stderr,"  T3: PC+0x8e0 -> 0x%llx\n",(unsigned long long)v);
      } else fprintf(stderr,"  T3: PC+0x8e0 unreadable\n");
    }

    /* T4: PCM full scan for camera position */
    if(pcm){
        tgts[ntgt]=(tgt_t){"PCM",pcm,0x0,0x800,true}; ntgt++;
        fprintf(stderr,"  T4: PCM 0x%llx\n",(unsigned long long)pcm);
    }

    /* T5-T7: extra PC offsets that might be the real pawn */
    static const uint32_t extra_pco[]={0x340,0x350,0x360,0x370,0x380,0x390,0x3a0,0x3b0,
                                        0x3c0,0x3d8,0x3e0,0x3e8,0x3f0,0x448,0x450,0x460,
                                        0x468,0x470,0x478,0x490,0x498,0x4a0,0x500,0x508,
                                        0x800,0x808,0x810,0x818,0x820,0x828,0x830,0x838,
                                        0x840,0x848,0x850,0x858,0x860,0x868,0x870,0x878,
                                        0x880,0x888,0x890,0x898,0x8a0,0x8a8,0x8b0,0x8b8,
                                        0x8c0,0x8c8,0x8d8,0x8e8,0x8f0,0x8f8};
    for(int ei=0;ei<(int)(sizeof(extra_pco)/sizeof(extra_pco[0]))&&ntgt<MAX_TGT;ei++){
        uint64_t v=0; rp(pc+extra_pco[ei],&v);
        if(!pp(v)||in_mp(v,mpage,nmp)) continue;
        bool dup=false;
        for(int j=0;j<ntgt;j++) if(tgts[j].addr==v){dup=true;break;}
        if(dup) continue;
        /* quick check: does this target have float positions? */
        uint8_t tb[0x400];
        if(!mr(v,tb,0x400)) continue;
        int hits=0;
        for(int off=0;off+12<=0x400;off+=4){
            float fx,fy,fz;
            memcpy(&fx,tb+off,4); memcpy(&fy,tb+off+4,4); memcpy(&fz,tb+off+8,4);
            if(!isfinite(fx)||!isfinite(fy)||!isfinite(fz)) continue;
            float m=sqrtf(fx*fx+fy*fy+fz*fz);
            if(m>5000&&m<5e5&&(fabsf(fx)>100||fabsf(fy)>100||fabsf(fz)>100)) hits++;
        }
        if(hits>=2){
            char *nm=malloc(32); snprintf(nm,32,"PC+0x%x",extra_pco[ei]);
            tgts[ntgt]=(tgt_t){nm,v,0x0,0x400,true}; ntgt++;
            fprintf(stderr,"  T%d: %s -> 0x%llx (flt=%d)\n",ntgt-1,nm,(unsigned long long)v,hits);
        }
    }

    fprintf(stderr,"Targets resolved: %d\n\n",ntgt);

    /* ---- PHASE 2: ONE-TIME FULL SCAN ---- */
    fprintf(stderr,"--- Full position scan ---\n");
    for(int i=0;i<ntgt;i++){
        if(!tgts[i].ok) continue;
        uint8_t *buf=calloc(1,tgts[i].rlen);
        if(!mr(tgts[i].addr+tgts[i].roff,buf,tgts[i].rlen)){
            fprintf(stderr,"  %s: read failed\n",tgts[i].name);
            tgts[i].ok=false; free(buf); continue;
        }
        fprintf(g_det,"--- %s @ 0x%llx ---\n",tgts[i].name,(unsigned long long)tgts[i].addr);
        hexdump_f(tgts[i].addr+tgts[i].roff, tgts[i].rlen>512?16:(int)(tgts[i].rlen/32));

        int hits=scan_positions(buf,tgts[i].rlen,g_det,tgts[i].name,true,true);
        fprintf(stderr,"  %s: %d position hits\n",tgts[i].name,hits);
        free(buf);
    }

    /* ---- PHASE 3: TIGHT LOOP ---- */
    fprintf(stderr,"\n--- Tight monitor (%d samples x %dms) — MUOVITI! ---\n",
            N_SAMPLES,SAMPLE_MS);
    fprintf(g_det,"\n--- TIGHT MONITOR ---\n");

    /* initial snapshot */
    uint8_t **snap0=calloc(ntgt,sizeof(uint8_t*));
    for(int i=0;i<ntgt;i++){
        if(!tgts[i].ok) continue;
        snap0[i]=calloc(1,tgts[i].rlen);
        mr(tgts[i].addr+tgts[i].roff,snap0[i],tgts[i].rlen);
    }

    /* also read yaw for movement confirmation */
    float yaw0=0; rf(pc+0x320,&yaw0);

    /* sample loop */
    typedef struct { int tgt_idx; int sample; uint32_t first_ch; int n_ch; } move_t;
    move_t moves[N_SAMPLES*MAX_TGT];
    int nmoves=0;

    for(int s=0;s<N_SAMPLES;s++){
        msleep(SAMPLE_MS);
        for(int i=0;i<ntgt;i++){
            if(!tgts[i].ok||!snap0[i]) continue;
            uint8_t *cur=calloc(1,tgts[i].rlen);
            if(!mr(tgts[i].addr+tgts[i].roff,cur,tgts[i].rlen)){free(cur);continue;}
            int ch=0; uint32_t first=0xFFFF;
            for(uint32_t b=0;b<tgts[i].rlen;b++){
                if(snap0[i][b]!=cur[b]){ch++;if(b<first)first=b;}
            }
            if(ch>0 && nmoves<N_SAMPLES*MAX_TGT){
                moves[nmoves].tgt_idx=i;
                moves[nmoves].sample=s;
                moves[nmoves].first_ch=first;
                moves[nmoves].n_ch=ch;
                nmoves++;

                /* on first detection, log positions at changed region */
                bool first_time=true;
                for(int m=0;m<nmoves-1;m++)
                    if(moves[m].tgt_idx==i){first_time=false;break;}
                if(first_time){
                    fprintf(stderr,"  [s%d] %s MOVED ch=%d first=+0x%x\n",
                            s,tgts[i].name,ch,first);
                    fprintf(g_det,"\nFIRST MOVE: %s sample=%d ch=%d first=+0x%x\n",
                            tgts[i].name,s,ch,first);

                    /* scan changed region for positions */
                    int ds=(first>16?first-16:0)&~3;
                    int de=first+ch+32;
                    if(de>(int)tgts[i].rlen) de=tgts[i].rlen;
                    for(int off=ds;off+12<=de;off+=4){
                        float fx,fy,fz;
                        memcpy(&fx,cur+off,4); memcpy(&fy,cur+off+4,4); memcpy(&fz,cur+off+8,4);
                        if(!isfinite(fx)||!isfinite(fy)||!isfinite(fz)) continue;
                        float m=sqrtf(fx*fx+fy*fy+fz*fz);
                        int nz=(fabsf(fx)>10)+(fabsf(fy)>10)+(fabsf(fz)>10);
                        if(m>500&&m<5e5&&nz>=2)
                            fprintf(g_det,"  +0x%x flt(%.1f,%.1f,%.1f) m=%.0f\n",
                                    off,fx,fy,fz,m);
                    }
                    for(int off=ds&~7;off+24<=de;off+=8){
                        double dx,dy,dz;
                        memcpy(&dx,cur+off,8); memcpy(&dy,cur+off+8,8); memcpy(&dz,cur+off+16,8);
                        if(!isfinite(dx)||!isfinite(dy)||!isfinite(dz)) continue;
                        double m=sqrt(dx*dx+dy*dy+dz*dz);
                        int nz=(fabs(dx)>10)+(fabs(dy)>10)+(fabs(dz)>10);
                        if(m>500&&m<5e6&&nz>=2)
                            fprintf(g_det,"  +0x%x dbl(%.1f,%.1f,%.1f) m=%.0f\n",
                                    off,dx,dy,dz,m);
                    }

                    /* hex dump the changed region */
                    fprintf(g_det,"  hex at change:\n");
                    int hstart=(first/32)*32;
                    for(int r=0;r<4;r++){
                        int o=hstart+r*32;
                        if(o+32>(int)tgts[i].rlen) break;
                        fprintf(g_det,"    +%03x: ",o);
                        for(int j=0;j<32;j++){
                            fprintf(g_det,"%02x",cur[o+j]);
                            if(j%8==7) fprintf(g_det," ");
                        }
                        fprintf(g_det,"\n");
                    }
                }
            }
            /* update snapshot for next comparison */
            memcpy(snap0[i],cur,tgts[i].rlen);
            free(cur);
        }
    }

    float yaw1=0; rf(pc+0x320,&yaw1);
    fprintf(stderr,"\nYaw: %.1f -> %.1f (delta=%.1f)\n",yaw0,yaw1,yaw1-yaw0);

    /* ---- PHASE 4: SUMMARY ---- */
    fprintf(stderr,"\n=============================\n");
    fprintf(stderr,"=== RISULTATO ===\n");

    /* per-target movement summary */
    for(int i=0;i<ntgt;i++){
        if(!tgts[i].ok) continue;
        int move_count=0, total_ch=0;
        for(int m=0;m<nmoves;m++){
            if(moves[m].tgt_idx==i){move_count++;total_ch+=moves[m].n_ch;}
        }
        const char *status=move_count>0?"*** MUOVE ***":"fermo";
        fprintf(stderr,"  %s: %s (%d/%d samples, avg %d byte)\n",
                tgts[i].name,status,move_count,N_SAMPLES,
                move_count?total_ch/move_count:0);
        fprintf(g_det,"\n%s: moves=%d/%d avg_ch=%d\n",
                tgts[i].name,move_count,N_SAMPLES,
                move_count?total_ch/move_count:0);
    }

    fprintf(stderr,"\nYaw delta: %.1f (>0 = ti stai muovendo)\n",fabsf(yaw1-yaw0));
    fprintf(stderr,"=============================\n");
    fprintf(stderr,"Dettagli: %s\n",DETAIL_PATH);
    fprintf(stderr,"Per mandare:\n");
    fprintf(stderr,"  cat %s\n",DETAIL_PATH);
    fprintf(stderr,"=============================\n");

    fprintf(g_det,"\nyaw: %.1f -> %.1f delta=%.1f\n",yaw0,yaw1,yaw1-yaw0);

    for(int i=0;i<ntgt;i++) free(snap0[i]);
    free(snap0); free(mpage);
    return 0;
}
