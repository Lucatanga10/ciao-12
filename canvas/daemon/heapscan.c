/*
 * ojbs heapscan v4 — float position probe
 * Exhaustive float+double scan on PC fields, manager 0xE0 elements,
 * and PlayerState array. 2-sec diff on everything.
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
#include <sys/uio.h>

#define MODULE_NAME   "libUnreal.so"
#define GWORLD_RVA    0x19cec360
#define DETAIL_PATH   "/data/local/tmp/ojbs/heapscan_detail.txt"
#define DELAY_SEC     10
#define MAX_MOD_PAGES 512
#define MAX_REGIONS   8192
#define SCAN_BUF      (4*1024*1024)
#define MAX_SNAP      600

static pid_t g_pid;
static FILE *g_det;

static bool mr(uint64_t a, void *b, size_t l) {
    struct iovec loc={b,l}, rem={(void*)a,l};
    return process_vm_readv(g_pid,&loc,1,&rem,1,0)==(ssize_t)l;
}
static bool rp(uint64_t a, uint64_t *o) { *o=0; return mr(a,o,8); }
static bool r32(uint64_t a, uint32_t *o) { *o=0; return mr(a,o,4); }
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

static int collect_heap(reg_t *o, int mx) {
    char p[64]; snprintf(p,sizeof(p),"/proc/%d/maps",g_pid);
    FILE *f=fopen(p,"r"); if(!f) return 0;
    int n=0; char l[512];
    while(fgets(l,sizeof(l),f)&&n<mx){
        uint64_t lo,hi; char pm[8]={0};
        if(sscanf(l,"%lx-%lx %4s",&lo,&hi,pm)<3) continue;
        if(pm[0]!='r'||hi-lo<4096) continue;
        if(strchr(l+50,'/')) continue;
        if(strstr(l,"[vdso]")||strstr(l,"[stack]")) continue;
        o[n].s=lo; o[n].e=hi; n++;
    }
    fclose(f); return n;
}

static bool in_mp(uint64_t a, reg_t *mp, int nmp) {
    for(int i=0;i<nmp;i++) if(a>=mp[i].s&&a<mp[i].e) return true;
    return false;
}

/* scan buffer for float position triples */
static int scan_floats(uint64_t base, const uint8_t *buf, int len,
                       FILE *out, const char *lbl, bool verbose) {
    int found=0;
    for(int off=0;off+12<=len;off+=4){
        float fx,fy,fz;
        memcpy(&fx,buf+off,4); memcpy(&fy,buf+off+4,4); memcpy(&fz,buf+off+8,4);
        if(!isfinite(fx)||!isfinite(fy)||!isfinite(fz)) continue;
        float m=sqrtf(fx*fx+fy*fy+fz*fz);
        int nz=(fabsf(fx)>10)+(fabsf(fy)>10)+(fabsf(fz)>10);
        if(m>1000&&m<5e5&&nz>=2){
            if(verbose||found<8)
                fprintf(out,"  %s+0x%x flt(%.1f,%.1f,%.1f) m=%.0f\n",
                        lbl,off,fx,fy,fz,m);
            found++;
        }
    }
    return found;
}

/* scan buffer for double position triples */
static int scan_doubles(uint64_t base, const uint8_t *buf, int len,
                        FILE *out, const char *lbl, bool verbose) {
    int found=0;
    for(int off=0;off+24<=len;off+=8){
        double dx,dy,dz;
        memcpy(&dx,buf+off,8); memcpy(&dy,buf+off+8,8); memcpy(&dz,buf+off+16,8);
        if(!isfinite(dx)||!isfinite(dy)||!isfinite(dz)) continue;
        double m=sqrt(dx*dx+dy*dy+dz*dz);
        int nz=(fabs(dx)>10)+(fabs(dy)>10)+(fabs(dz)>10);
        if(m>1000&&m<5e6&&nz>=2){
            if(verbose||found<8)
                fprintf(out,"  %s+0x%x dbl(%.1f,%.1f,%.1f) m=%.0f\n",
                        lbl,off,dx,dy,dz,m);
            found++;
        }
    }
    return found;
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

/* ========== main ========== */
int main(void)
{
    fprintf(stderr,"=== ojbs heap scanner v4 — float probe ===\n\n");
    fprintf(stderr,"Apri Fortnite, entra in partita e MUOVITI!\n");
    fprintf(stderr,"Lo scanner parte tra %d secondi...\n\n",DELAY_SEC);
    for(int s=DELAY_SEC;s>0;s--){fprintf(stderr,"\r  %d...  ",s);fflush(stderr);sleep(1);}
    fprintf(stderr,"\r  VIA!    \n\n");

    g_pid=find_pid("com.epicgames.fortnite");
    if(!g_pid){fprintf(stderr,"[!] Fortnite non trovato\n");return 1;}
    fprintf(stderr,"PID: %d\n",g_pid);

    uint64_t mb=0,ms=0;
    if(!find_module(MODULE_NAME,&mb,&ms)){fprintf(stderr,"[!] modulo non trovato\n");return 1;}
    fprintf(stderr,"Module: 0x%llx +0x%llx\n",(unsigned long long)mb,(unsigned long long)ms);

    reg_t *mpage=calloc(MAX_MOD_PAGES,sizeof(reg_t));
    int nmp=collect_mod_pages(MODULE_NAME,mpage,MAX_MOD_PAGES);

    g_det=fopen(DETAIL_PATH,"w");
    if(!g_det){fprintf(stderr,"[!] no file\n");return 1;}
    fprintf(g_det,"=== heapscan v4 float probe ===\nPID:%d mod:0x%llx pages:%d\n\n",
            g_pid,(unsigned long long)mb,nmp);

    /* ---- CHAIN WALK ---- */
    fprintf(stderr,"\n--- Chain ---\n");
    uint64_t world=0; rp(mb+GWORLD_RVA,&world);
    if(!world){fprintf(stderr,"[!] GWorld NULL — sei in partita?\n");fclose(g_det);return 1;}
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
    uint64_t gs=0; rp(world+0x270,&gs);
    uint64_t pl=0;
    for(uint32_t po=0x28;po<=0x40;po+=8){rp(world+po,&pl);if(pp(pl))break;pl=0;}

    fprintf(stderr,"PC=0x%llx PCM=0x%llx GS=0x%llx PL=0x%llx\n",
            (unsigned long long)pc,(unsigned long long)pcm,
            (unsigned long long)gs,(unsigned long long)pl);
    fprintf(g_det,"PC=0x%llx PCM=0x%llx GS=0x%llx PL=0x%llx\n\n",
            (unsigned long long)pc,(unsigned long long)pcm,
            (unsigned long long)gs,(unsigned long long)pl);

    /* ---- PHASE 2: PC EXHAUSTIVE FIELD SCAN ---- */
    fprintf(stderr,"\n--- PC field scan (float+double) ---\n");
    fprintf(g_det,"--- PC FIELD SCAN ---\n");

    uint8_t pcbuf[0xC00];
    if(!mr(pc,pcbuf,0xC00)){fprintf(stderr,"[!] can't read PC\n");}

    typedef struct { uint64_t addr; uint32_t pc_off; int fhits; int dhits; } pc_target_t;
    pc_target_t pc_tgts[384];
    int n_pc_tgts=0;

    int total_fhits=0, total_dhits=0;
    for(uint32_t off=0;off+8<=0xC00;off+=8){
        uint64_t v;
        memcpy(&v,pcbuf+off,8);
        if(!pp(v)||in_mp(v,mpage,nmp)) continue;

        uint8_t tbuf[0x600];
        if(!mr(v,tbuf,0x600)) continue;

        char lbl[32]; snprintf(lbl,sizeof(lbl),"PC+0x%x->",off);
        int fh=scan_floats(v,tbuf,0x600,g_det,lbl,false);
        int dh=scan_doubles(v,tbuf,0x600,g_det,lbl,false);

        if(fh||dh){
            fprintf(stderr,"  PC+0x%03x -> 0x%llx flt=%d dbl=%d\n",
                    off,(unsigned long long)v,fh,dh);
            total_fhits+=fh; total_dhits+=dh;
        }

        if(n_pc_tgts<384){
            pc_tgts[n_pc_tgts].addr=v;
            pc_tgts[n_pc_tgts].pc_off=off;
            pc_tgts[n_pc_tgts].fhits=fh;
            pc_tgts[n_pc_tgts].dhits=dh;
            n_pc_tgts++;
        }

        /* also probe the target's pointer fields as RC candidates */
        for(uint32_t ro=0x80;ro+8<=0x200;ro+=8){
            uint64_t rc;
            memcpy(&rc,tbuf+ro,8);
            if(!pp(rc)||in_mp(rc,mpage,nmp)) continue;
            uint8_t rcbuf[0x400];
            if(!mr(rc,rcbuf,0x400)) continue;
            char rl[48]; snprintf(rl,sizeof(rl),"PC+0x%x->+0x%x->",off,ro);
            int rfh=scan_floats(rc,rcbuf,0x400,g_det,rl,false);
            int rdh=scan_doubles(rc,rcbuf,0x400,g_det,rl,false);
            if(rfh||rdh){
                fprintf(stderr,"    ->+0x%x -> 0x%llx flt=%d dbl=%d\n",
                        ro,(unsigned long long)rc,rfh,rdh);
                total_fhits+=rfh; total_dhits+=rdh;
            }
        }
    }
    fprintf(stderr,"PC targets: %d, positions: flt=%d dbl=%d\n",
            n_pc_tgts,total_fhits,total_dhits);

    /* ---- PHASE 3: MANAGER 0xE0 ELEMENTS ---- */
    fprintf(stderr,"\n--- Manager search ---\n");

    uint8_t needle[8]; memcpy(needle,&pc,8);
    reg_t *heap=calloc(MAX_REGIONS,sizeof(reg_t));
    int nheap=collect_heap(heap,MAX_REGIONS);
    uint8_t *sbuf=malloc(SCAN_BUF);
    uint64_t mgr=0;
    for(int ri=0;ri<nheap&&!mgr;ri++){
        uint64_t rs=heap[ri].s, rz=heap[ri].e-rs;
        for(uint64_t off=0;off<rz&&!mgr;){
            uint64_t ch=rz-off; if(ch>SCAN_BUF)ch=SCAN_BUF;
            if(!mr(rs+off,sbuf,ch)){off+=ch;continue;}
            for(uint64_t i=0;i+8<=ch;i+=8){
                if(memcmp(sbuf+i,needle,8)!=0) continue;
                uint64_t base=rs+off+i-8;
                uint64_t vt=0; rp(base,&vt);
                if(!in_mp(vt,mpage,nmp)) continue;
                uint64_t v150=0; rp(base+0x150,&v150);
                if(v150==pl||(pp(v150)&&v150!=pc)){
                    mgr=base;break;
                }
            }
            off+=ch;
        }
    }
    fprintf(stderr,"Manager: %s\n",mgr?"TROVATO":"non trovato");
    fprintf(g_det,"\n--- MANAGER ---\nmgr=0x%llx\n",(unsigned long long)mgr);

    /* read the 0xE0-stride array from manager */
    uint64_t e0_elems[64]; int n_e0=0;
    int e0_fhits=0;
    if(mgr){
        for(uint32_t mo=0x228;mo+8<=0x378;mo+=8){
            uint64_t v=0; rp(mgr+mo,&v);
            if(pp(v)&&n_e0<64) e0_elems[n_e0++]=v;
        }
        fprintf(stderr,"0xE0-stride elements: %d\n",n_e0);
        fprintf(g_det,"0xE0 elements: %d\n",n_e0);

        /* hex dump first 3 */
        for(int i=0;i<3&&i<n_e0;i++){
            fprintf(g_det,"\nE0 elem #%d: 0x%llx\n",i,(unsigned long long)e0_elems[i]);
            hexdump_f(e0_elems[i],7);
        }

        /* float + double scan on each */
        for(int i=0;i<n_e0;i++){
            uint8_t eb[0xE0];
            if(!mr(e0_elems[i],eb,0xE0)) continue;
            char lbl[32]; snprintf(lbl,sizeof(lbl),"E0[%d]",i);
            int fh=scan_floats(e0_elems[i],eb,0xE0,g_det,lbl,true);
            int dh=scan_doubles(e0_elems[i],eb,0xE0,g_det,lbl,true);
            if(fh||dh){
                fprintf(stderr,"  E0[%d] 0x%llx flt=%d dbl=%d\n",
                        i,(unsigned long long)e0_elems[i],fh,dh);
                e0_fhits+=fh;
            }
        }
        fprintf(stderr,"E0 float hits: %d\n",e0_fhits);
    }

    /* ---- PHASE 4: PLAYERSTATE FLOAT SCAN ---- */
    fprintf(stderr,"\n--- PlayerState scan ---\n");
    fprintf(g_det,"\n--- PLAYERSTATE SCAN ---\n");

    uint64_t pa_data=0,pa_cnt=0;
    rp(gs+0x138,&pa_data); r32(gs+0x140,(uint32_t*)&pa_cnt);
    if(pa_cnt>200) pa_cnt=200;
    fprintf(stderr,"PA: %llu entries\n",(unsigned long long)pa_cnt);

    uint64_t ps_addrs[200]; int n_ps=0;
    int ps_fhits=0, ps_dhits=0;
    for(uint64_t i=0;i<pa_cnt&&n_ps<200;i++){
        uint64_t ps=0; rp(pa_data+i*8,&ps);
        if(!pp(ps)) continue;
        ps_addrs[n_ps]=ps;

        uint8_t psbuf[0x600];
        if(!mr(ps,psbuf,0x600)){n_ps++;continue;}

        char lbl[32]; snprintf(lbl,sizeof(lbl),"PS[%d]",n_ps);
        int fh=scan_floats(ps,psbuf,0x600,g_det,lbl,n_ps<5);
        int dh=scan_doubles(ps,psbuf,0x600,g_det,lbl,n_ps<5);

        if(fh||dh){
            if(n_ps<20)
                fprintf(stderr,"  PS[%d] 0x%llx flt=%d dbl=%d\n",
                        n_ps,(unsigned long long)ps,fh,dh);
            ps_fhits+=fh; ps_dhits+=dh;
        }

        /* hex dump first 2 PS to file */
        if(n_ps<2){
            fprintf(g_det,"\nPS[%d] hex 0x%llx:\n",n_ps,(unsigned long long)ps);
            hexdump_f(ps,12);
        }
        n_ps++;
    }
    fprintf(stderr,"PS: %d read, flt=%d dbl=%d\n",n_ps,ps_fhits,ps_dhits);

    /* also probe PS sub-objects (first 10 PS, follow pointers) */
    fprintf(g_det,"\n--- PS sub-object probe ---\n");
    int sub_fhits=0;
    for(int pi=0;pi<10&&pi<n_ps;pi++){
        uint8_t psbuf[0x600];
        if(!mr(ps_addrs[pi],psbuf,0x600)) continue;
        for(uint32_t fo=0x80;fo+8<=0x400;fo+=8){
            uint64_t sv;
            memcpy(&sv,psbuf+fo,8);
            if(!pp(sv)||in_mp(sv,mpage,nmp)) continue;
            uint8_t sub[0x400];
            if(!mr(sv,sub,0x400)) continue;
            char lbl[48]; snprintf(lbl,sizeof(lbl),"PS[%d]+0x%x->",pi,fo);
            int sfh=scan_floats(sv,sub,0x400,g_det,lbl,false);
            int sdh=scan_doubles(sv,sub,0x400,g_det,lbl,false);
            if(sfh||sdh){
                sub_fhits+=sfh;
                if(sub_fhits<=5)
                    fprintf(stderr,"  PS[%d]+0x%x -> 0x%llx flt=%d dbl=%d\n",
                            pi,fo,(unsigned long long)sv,sfh,sdh);
            }
        }
    }
    fprintf(stderr,"PS sub-object float hits: %d\n",sub_fhits);

    /* ---- PHASE 5: DIFF (2 seconds) ---- */
    fprintf(stderr,"\n--- Diff (2 sec — MUOVITI!) ---\n");
    fprintf(g_det,"\n--- DIFF ---\n");

    typedef struct { uint64_t addr; uint8_t d[0x200]; } snap_t;
    snap_t *snaps=calloc(MAX_SNAP,sizeof(snap_t));
    int ns=0;

    /* snapshot PC targets that had position hits first */
    for(int i=0;i<n_pc_tgts&&ns<MAX_SNAP;i++){
        if(pc_tgts[i].fhits||pc_tgts[i].dhits){
            snaps[ns].addr=pc_tgts[i].addr;
            mr(pc_tgts[i].addr,snaps[ns].d,0x200);
            ns++;
        }
    }
    /* then some without hits for discovery */
    for(int i=0;i<n_pc_tgts&&ns<(MAX_SNAP/3);i++){
        if(!pc_tgts[i].fhits&&!pc_tgts[i].dhits){
            bool dup=false;
            for(int j=0;j<ns;j++) if(snaps[j].addr==pc_tgts[i].addr){dup=true;break;}
            if(!dup){
                snaps[ns].addr=pc_tgts[i].addr;
                mr(pc_tgts[i].addr,snaps[ns].d,0x200);
                ns++;
            }
        }
    }

    /* snapshot 0xE0 elements */
    for(int i=0;i<n_e0&&ns<MAX_SNAP;i++){
        snaps[ns].addr=e0_elems[i];
        mr(e0_elems[i],snaps[ns].d,0xE0);
        ns++;
    }

    /* snapshot first 80 PlayerStates */
    for(int i=0;i<80&&i<n_ps&&ns<MAX_SNAP;i++){
        snaps[ns].addr=ps_addrs[i];
        mr(ps_addrs[i],snaps[ns].d,0x200);
        ns++;
    }

    fprintf(stderr,"Snap: %d oggetti, aspetto 2 sec...\n",ns);
    sleep(2);

    int movers=0;
    for(int si=0;si<ns;si++){
        uint8_t d2[0x200];
        int rsz=0x200;
        /* E0 elements are only 0xE0 bytes */
        bool is_e0=false;
        for(int i=0;i<n_e0;i++) if(snaps[si].addr==e0_elems[i]){is_e0=true;break;}
        if(is_e0) rsz=0xE0;

        if(!mr(snaps[si].addr,d2,rsz)) continue;
        int ch=0, first=-1;
        for(int b=0;b<rsz;b++){
            if(snaps[si].d[b]!=d2[b]){ch++;if(first<0)first=b;}
        }
        if(ch==0) continue;
        movers++;
        fprintf(stderr,"  MOVED: 0x%llx ch=%d first=+0x%x\n",
                (unsigned long long)snaps[si].addr,ch,first);
        fprintf(g_det,"MOVED: 0x%llx ch=%d first=+0x%x\n",
                (unsigned long long)snaps[si].addr,ch,first);

        /* float + double position scan on changed region */
        int ds=(first>12?first-12:0)&~3;
        for(uint32_t off=ds;off+12<=(uint32_t)rsz;off+=4){
            float fx,fy,fz;
            memcpy(&fx,d2+off,4); memcpy(&fy,d2+off+4,4); memcpy(&fz,d2+off+8,4);
            if(!isfinite(fx)||!isfinite(fy)||!isfinite(fz)) continue;
            float m=sqrtf(fx*fx+fy*fy+fz*fz);
            int nz=(fabsf(fx)>10)+(fabsf(fy)>10)+(fabsf(fz)>10);
            if(m>1000&&m<5e5&&nz>=2){
                fprintf(stderr,"    +0x%x flt(%.1f,%.1f,%.1f)\n",off,fx,fy,fz);
                fprintf(g_det,"  +0x%x flt(%.1f,%.1f,%.1f) m=%.0f\n",off,fx,fy,fz,m);
            }
        }
        for(uint32_t off=ds&~7;off+24<=(uint32_t)rsz;off+=8){
            double dx,dy,dz;
            memcpy(&dx,d2+off,8); memcpy(&dy,d2+off+8,8); memcpy(&dz,d2+off+16,8);
            if(!isfinite(dx)||!isfinite(dy)||!isfinite(dz)) continue;
            double m=sqrt(dx*dx+dy*dy+dz*dz);
            int nz=(fabs(dx)>10)+(fabs(dy)>10)+(fabs(dz)>10);
            if(m>1000&&m<5e6&&nz>=2){
                fprintf(stderr,"    +0x%x dbl(%.1f,%.1f,%.1f)\n",off,dx,dy,dz);
                fprintf(g_det,"  +0x%x dbl(%.1f,%.1f,%.1f) m=%.0f\n",off,dx,dy,dz,m);
            }
        }
    }
    fprintf(stderr,"\nDiff: %d/%d mossi\n",movers,ns);

    /* ---- SUMMARY ---- */
    fprintf(stderr,"\n=============================\n");
    fprintf(stderr,"=== RISULTATO ===\n");
    fprintf(stderr,"PC targets:       %d (flt=%d dbl=%d)\n",n_pc_tgts,total_fhits,total_dhits);
    fprintf(stderr,"Manager:          %s\n",mgr?"TROVATO":"non trovato");
    fprintf(stderr,"E0 elements:      %d (flt=%d)\n",n_e0,e0_fhits);
    fprintf(stderr,"PlayerStates:     %d (flt=%d dbl=%d sub=%d)\n",
            n_ps,ps_fhits,ps_dhits,sub_fhits);
    fprintf(stderr,"Movers (2s):      %d/%d\n",movers,ns);
    fprintf(stderr,"=============================\n");
    fprintf(stderr,"Dettagli: %s\n",DETAIL_PATH);
    fprintf(stderr,"Per mandare:\n");
    fprintf(stderr,"  cat %s\n",DETAIL_PATH);
    fprintf(stderr,"=============================\n");

    fprintf(g_det,"\n=== SUMMARY ===\n");
    fprintf(g_det,"pc_tgts=%d flt=%d dbl=%d\n",n_pc_tgts,total_fhits,total_dhits);
    fprintf(g_det,"mgr=%s e0=%d e0_flt=%d\n",mgr?"yes":"no",n_e0,e0_fhits);
    fprintf(g_det,"ps=%d ps_flt=%d ps_dbl=%d sub_flt=%d\n",n_ps,ps_fhits,ps_dhits,sub_fhits);
    fprintf(g_det,"movers=%d/%d\n",movers,ns);

    fclose(g_det);
    free(sbuf); free(heap); free(mpage); free(snaps);
    return 0;
}
