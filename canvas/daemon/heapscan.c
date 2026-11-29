/*
 * ojbs heapscan v3 — deep probe
 * Finds the manager object, probes ALL its pointers for positions,
 * deep-probes the local pawn, diffs everything for 2 sec.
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
#define SCAN_BUF      (4*1024*1024)
#define DETAIL_PATH   "/data/local/tmp/ojbs/heapscan_detail.txt"
#define DELAY_SEC     10
#define MAX_MOD_PAGES 512
#define MAX_REGIONS   8192
#define MAX_MGRS      8
#define MAX_SNAP      400

static pid_t g_pid;
static FILE *g_det;

static bool mr(uint64_t a, void *b, size_t l) {
    struct iovec loc={b,l}, rem={(void*)a,l};
    return process_vm_readv(g_pid,&loc,1,&rem,1,0)==(ssize_t)l;
}
static bool rp(uint64_t a, uint64_t *o) { *o=0; return mr(a,o,8); }
static bool r32(uint64_t a, uint32_t *o) { *o=0; return mr(a,o,4); }
static bool rf(uint64_t a, float *o) { *o=0; return mr(a,o,4); }
static bool pp(uint64_t p) { return p>0x100000ULL && p<0x7fffffffffffULL; }

typedef struct { uint64_t s, e; } reg_t;

static pid_t find_pid(const char *nm) {
    DIR *d=opendir("/proc"); if(!d) return 0;
    struct dirent *e; pid_t f=0;
    while((e=readdir(d))!=NULL) {
        if(e->d_name[0]<'0'||e->d_name[0]>'9') continue;
        char p[256]; snprintf(p,sizeof(p),"/proc/%s/cmdline",e->d_name);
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
        char *sl=strchr(l+50,'/');
        if(sl) continue;
        if(strstr(l,"[vdso]")||strstr(l,"[stack]")) continue;
        o[n].s=lo; o[n].e=hi; n++;
    }
    fclose(f); return n;
}

static bool in_mp(uint64_t a, reg_t *mp, int nmp) {
    for(int i=0;i<nmp;i++) if(a>=mp[i].s&&a<mp[i].e) return true;
    return false;
}

static bool is_uobj(uint64_t a, reg_t *mp, int nmp) {
    uint64_t vt=0; if(!rp(a,&vt)) return false;
    if(!in_mp(vt,mp,nmp)) return false;
    uint32_t idx=0; r32(a+0x0C,&idx);
    return idx>0&&idx<10000000;
}

/* position probe — returns best pos found */
typedef struct { double x,y,z; uint32_t rc_off, pos_off; bool via_rc; } pos_result;

static bool probe_pos_deep(uint64_t obj, reg_t *mp, int nmp, pos_result *best) {
    static const uint32_t rco[]={
        0x100,0x110,0x120,0x130,0x140,0x150,0x160,0x168,0x180,0x198,0x1A0,0x1B0};
    static const uint32_t pof[]={
        0x0F0,0x100,0x110,0x120,0x130,0x140,0x150,0x160,0x170,0x180,
        0x1D0,0x1E0,0x1F0,0x200,0x210,0x220,0x230,0x240,0x250};
    bool found=false;
    for(int ri=0;ri<(int)(sizeof(rco)/sizeof(rco[0]));ri++){
        uint64_t rc=0; rp(obj+rco[ri],&rc);
        if(!pp(rc)||in_mp(rc,mp,nmp)) continue;
        for(int pi=0;pi<(int)(sizeof(pof)/sizeof(pof[0]));pi++){
            double d[3];
            if(!mr(rc+pof[pi],d,24)) continue;
            if(!isfinite(d[0])||!isfinite(d[1])||!isfinite(d[2])) continue;
            double m=sqrt(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
            int nz=(fabs(d[0])>1)+(fabs(d[1])>1)+(fabs(d[2])>1);
            if(m>100&&m<2e7&&nz>=2){
                fprintf(g_det,"  RC+0x%x pos@0x%x dbl(%.1f,%.1f,%.1f) m=%.0f\n",
                        rco[ri],pof[pi],d[0],d[1],d[2],m);
                if(!found||m>best->x*best->x+best->y*best->y+best->z*best->z){
                    best->x=d[0]; best->y=d[1]; best->z=d[2];
                    best->rc_off=rco[ri]; best->pos_off=pof[pi]; best->via_rc=true;
                    found=true;
                }
            }
        }
    }
    for(uint32_t io=0x80;io+24<=0x600;io+=8){
        double d[3];
        if(!mr(obj+io,d,24)) continue;
        if(!isfinite(d[0])||!isfinite(d[1])||!isfinite(d[2])) continue;
        double m=sqrt(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
        int nz=(fabs(d[0])>1)+(fabs(d[1])>1)+(fabs(d[2])>1);
        if(m>100&&m<2e7&&nz>=2){
            fprintf(g_det,"  INL+0x%x dbl(%.1f,%.1f,%.1f) m=%.0f\n",
                    io,d[0],d[1],d[2],m);
            if(!found){
                best->x=d[0]; best->y=d[1]; best->z=d[2];
                best->rc_off=0; best->pos_off=io; best->via_rc=false;
                found=true;
            }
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
    fprintf(stderr,"=== ojbs heap scanner v3 — deep probe ===\n\n");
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

    reg_t *mp=calloc(MAX_MOD_PAGES,sizeof(reg_t));
    int nmp=collect_mod_pages(MODULE_NAME,mp,MAX_MOD_PAGES);

    g_det=fopen(DETAIL_PATH,"w");
    if(!g_det){fprintf(stderr,"[!] no file\n");return 1;}
    fprintf(g_det,"=== heapscan v3 deep probe ===\nPID:%d mod:0x%llx pages:%d\n",
            g_pid,(unsigned long long)mb,nmp);

    /* ---- CHAIN WALK ---- */
    fprintf(stderr,"\n--- Chain ---\n");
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
    uint64_t gs=0; rp(world+0x270,&gs);
    uint64_t pl=0; rp(world+0x28,&pl);
    if(!pp(pl)) rp(world+0x30,&pl);
    if(!pp(pl)) rp(world+0x38,&pl);
    uint64_t pawn=0; rp(pc+0x3d0,&pawn);

    fprintf(stderr,"PC=0x%llx PCM=0x%llx GS=0x%llx PL=0x%llx pawn=0x%llx\n",
            (unsigned long long)pc,(unsigned long long)pcm,
            (unsigned long long)gs,(unsigned long long)pl,
            (unsigned long long)pawn);
    fprintf(g_det,"PC=0x%llx PCM=0x%llx GS=0x%llx PL=0x%llx pawn=0x%llx\n",
            (unsigned long long)pc,(unsigned long long)pcm,
            (unsigned long long)gs,(unsigned long long)pl,
            (unsigned long long)pawn);

    /* ---- FIND MANAGER via PC heap scan ---- */
    fprintf(stderr,"\n--- Manager search ---\n");
    uint8_t needle[8]; memcpy(needle,&pc,8);
    reg_t *heap=calloc(MAX_REGIONS,sizeof(reg_t));
    int nheap=collect_heap(heap,MAX_REGIONS);
    uint8_t *sbuf=malloc(SCAN_BUF);

    uint64_t mgr=0;
    uint64_t pc_hits[64]; int n_pc_hits=0;

    for(int ri=0;ri<nheap&&n_pc_hits<64;ri++){
        uint64_t rs=heap[ri].s, rz=heap[ri].e-rs;
        for(uint64_t off=0;off<rz&&n_pc_hits<64;){
            uint64_t ch=rz-off; if(ch>SCAN_BUF)ch=SCAN_BUF;
            if(!mr(rs+off,sbuf,ch)){off+=ch;continue;}
            for(uint64_t i=0;i+8<=ch&&n_pc_hits<64;i+=8){
                if(memcmp(sbuf+i,needle,8)!=0) continue;
                uint64_t ha=rs+off+i;
                pc_hits[n_pc_hits++]=ha;
            }
            off+=ch;
        }
    }
    fprintf(stderr,"PC refs found: %d\n",n_pc_hits);

    /* find the one with PersistentLevel at base+0x150 */
    for(int i=0;i<n_pc_hits;i++){
        uint64_t base=pc_hits[i]-8;
        uint64_t v150=0; rp(base+0x150,&v150);
        if(v150==pl||(pp(v150)&&v150!=pc&&v150!=pcm)){
            uint64_t v0=0; rp(base,&v0);
            if(in_mp(v0,mp,nmp)){
                mgr=base;
                fprintf(stderr,"Manager: 0x%llx (PL@+0x150=0x%llx)\n",
                        (unsigned long long)mgr,(unsigned long long)v150);
                break;
            }
        }
    }

    /* also try PC at other offsets */
    if(!mgr){
        for(int i=0;i<n_pc_hits;i++){
            for(int bk=0;bk<=0x20;bk+=8){
                uint64_t base=pc_hits[i]-bk;
                if(!is_uobj(base,mp,nmp)) continue;
                /* check if any field +0x100..0x200 equals PL */
                for(uint32_t fo=0x100;fo<=0x200;fo+=8){
                    uint64_t v=0; rp(base+fo,&v);
                    if(v==pl){mgr=base;break;}
                }
                if(mgr) break;
            }
            if(mgr) break;
        }
        if(mgr) fprintf(stderr,"Manager(alt): 0x%llx\n",(unsigned long long)mgr);
    }

    fprintf(g_det,"\n--- Manager ---\nmgr=0x%llx\n",(unsigned long long)mgr);

    /* ---- READ MANAGER POINTERS ---- */
    uint64_t mgr_ptrs[128]; int n_mgr_ptrs=0;
    if(mgr){
        fprintf(stderr,"\n--- Manager pointers ---\n");
        fprintf(g_det,"\nManager hex dump:\n");
        hexdump_f(mgr,32);

        for(uint32_t o=0x008;o+8<=0x400;o+=8){
            uint64_t v=0; rp(mgr+o,&v);
            if(pp(v)&&v!=pc&&v!=pcm&&!in_mp(v,mp,nmp)){
                if(n_mgr_ptrs<128){
                    mgr_ptrs[n_mgr_ptrs++]=v;
                    fprintf(g_det,"  mgr+0x%03x = 0x%llx\n",o,(unsigned long long)v);
                }
            }
        }
        fprintf(stderr,"Manager ptrs: %d\n",n_mgr_ptrs);
    }

    /* ---- PROBE MANAGER ELEMENTS ---- */
    fprintf(stderr,"\n--- Probe %d manager elements ---\n",n_mgr_ptrs);
    fprintf(g_det,"\n--- Manager element probe ---\n");

    int elem_with_pos=0;
    for(int i=0;i<n_mgr_ptrs;i++){
        uint64_t el=mgr_ptrs[i];
        bool is_uo=is_uobj(el,mp,nmp);
        fprintf(g_det,"\nElem #%d: 0x%llx uobj=%d\n",i,(unsigned long long)el,is_uo);

        pos_result pr={0};
        if(probe_pos_deep(el,mp,nmp,&pr)){
            elem_with_pos++;
            if(elem_with_pos<=10)
                fprintf(stderr,"  #%d: 0x%llx %s+0x%x pos@0x%x (%.0f,%.0f,%.0f)\n",
                        i,(unsigned long long)el,
                        pr.via_rc?"RC":"INL",pr.rc_off,pr.pos_off,
                        pr.x,pr.y,pr.z);
        }
    }
    fprintf(stderr,"Elements with positions: %d/%d\n",elem_with_pos,n_mgr_ptrs);

    /* ---- DEEP PROBE LOCAL PAWN ---- */
    fprintf(stderr,"\n--- Pawn deep probe ---\n");
    fprintf(g_det,"\n--- Pawn 0x%llx ---\n",(unsigned long long)pawn);

    if(pawn&&pp(pawn)){
        fprintf(g_det,"Pawn hex:\n");
        hexdump_f(pawn,24);

        /* try every field as RC and read position */
        fprintf(g_det,"\nPawn RC scan:\n");
        int pawn_pos_found=0;
        for(uint32_t rco=0x80;rco+8<=0x300;rco+=8){
            uint64_t rc=0; rp(pawn+rco,&rc);
            if(!pp(rc)||in_mp(rc,mp,nmp)) continue;
            for(uint32_t po=0x80;po+24<=0x300;po+=8){
                double d[3];
                if(!mr(rc+po,d,24)) continue;
                if(!isfinite(d[0])||!isfinite(d[1])||!isfinite(d[2])) continue;
                double m=sqrt(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
                int nz=(fabs(d[0])>1)+(fabs(d[1])>1)+(fabs(d[2])>1);
                if(m>100&&m<2e7&&nz>=2){
                    fprintf(g_det,"  pawn+0x%x->+0x%x dbl(%.1f,%.1f,%.1f) m=%.0f\n",
                            rco,po,d[0],d[1],d[2],m);
                    pawn_pos_found++;
                }
            }
        }
        fprintf(stderr,"Pawn RC positions found: %d\n",pawn_pos_found);

        /* inline position scan on pawn */
        fprintf(g_det,"\nPawn inline scan:\n");
        int pawn_inl=0;
        for(uint32_t io=0x80;io+24<=0x600;io+=8){
            double d[3];
            if(!mr(pawn+io,d,24)) continue;
            if(!isfinite(d[0])||!isfinite(d[1])||!isfinite(d[2])) continue;
            double m=sqrt(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
            int nz=(fabs(d[0])>1)+(fabs(d[1])>1)+(fabs(d[2])>1);
            if(m>100&&m<2e7&&nz>=2){
                fprintf(g_det,"  pawn+0x%x dbl(%.1f,%.1f,%.1f) m=%.0f\n",
                        io,d[0],d[1],d[2],m);
                pawn_inl++;
            }
        }
        fprintf(stderr,"Pawn inline positions: %d\n",pawn_inl);
    }

    /* ---- DIFF (2 seconds) ---- */
    fprintf(stderr,"\n--- Diff (2 sec — MUOVITI!) ---\n");
    fprintf(g_det,"\n--- Diff ---\n");

    typedef struct { uint64_t addr; uint8_t d[0x300]; } snap_t;
    snap_t *snaps=calloc(MAX_SNAP,sizeof(snap_t));
    int ns=0;

    /* snapshot pawn + its RCs */
    if(pawn&&pp(pawn)&&ns<MAX_SNAP){
        snaps[ns].addr=pawn; mr(pawn,snaps[ns].d,0x300); ns++;
        for(uint32_t rco=0x100;rco<=0x1B0&&ns<MAX_SNAP;rco+=0x10){
            uint64_t rc=0; rp(pawn+rco,&rc);
            if(pp(rc)&&!in_mp(rc,mp,nmp)){
                snaps[ns].addr=rc; mr(rc,snaps[ns].d,0x300); ns++;
            }
        }
    }

    /* snapshot manager elements (first 80) */
    for(int i=0;i<n_mgr_ptrs&&i<80&&ns<MAX_SNAP;i++){
        snaps[ns].addr=mgr_ptrs[i]; mr(mgr_ptrs[i],snaps[ns].d,0x300); ns++;
    }

    /* snapshot manager elements' RCs */
    for(int i=0;i<n_mgr_ptrs&&i<40&&ns<MAX_SNAP;i++){
        for(uint32_t rco=0x100;rco<=0x1B0&&ns<MAX_SNAP;rco+=0x20){
            uint64_t rc=0; rp(mgr_ptrs[i]+rco,&rc);
            if(pp(rc)&&!in_mp(rc,mp,nmp)){
                bool dup=false;
                for(int j=0;j<ns;j++) if(snaps[j].addr==rc){dup=true;break;}
                if(!dup){snaps[ns].addr=rc; mr(rc,snaps[ns].d,0x300); ns++;}
            }
        }
    }

    fprintf(stderr,"Snap1: %d oggetti, aspetto 2 sec...\n",ns);
    sleep(2);

    int movers=0;
    for(int si=0;si<ns;si++){
        uint8_t d2[0x300];
        if(!mr(snaps[si].addr,d2,0x300)) continue;
        int ch=0, first=-1;
        for(int b=0;b<0x300;b++){
            if(snaps[si].d[b]!=d2[b]){ch++;if(first<0)first=b;}
        }
        if(ch==0) continue;
        movers++;
        fprintf(stderr,"  MOVED: 0x%llx ch=%d first=+0x%x\n",
                (unsigned long long)snaps[si].addr,ch,first);
        fprintf(g_det,"MOVED: 0x%llx ch=%d first=+0x%x\n",
                (unsigned long long)snaps[si].addr,ch,first);

        /* scan for position in changed region */
        int ds=(first>24?first-24:0)&~7;
        for(uint32_t off=ds;off+24<=0x300;off+=8){
            double d[3];
            if(!mr(snaps[si].addr+off,d,24)) continue;
            if(!isfinite(d[0])||!isfinite(d[1])||!isfinite(d[2])) continue;
            double m=sqrt(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
            int nz=(fabs(d[0])>1)+(fabs(d[1])>1)+(fabs(d[2])>1);
            if(m>100&&m<2e7&&nz>=2){
                fprintf(stderr,"    +0x%x (%.1f,%.1f,%.1f)\n",off,d[0],d[1],d[2]);
                fprintf(g_det,"  +0x%x (%.1f,%.1f,%.1f) m=%.0f\n",off,d[0],d[1],d[2],m);
            }
        }
    }
    fprintf(stderr,"\nDiff: %d/%d mossi\n",movers,ns);

    /* ---- SUMMARY ---- */
    fprintf(stderr,"\n=============================\n");
    fprintf(stderr,"=== RISULTATO ===\n");
    fprintf(stderr,"Manager:          %s\n",mgr?"TROVATO":"non trovato");
    fprintf(stderr,"Manager ptrs:     %d\n",n_mgr_ptrs);
    fprintf(stderr,"Elem con pos:     %d\n",elem_with_pos);
    fprintf(stderr,"Movers (2s):      %d/%d\n",movers,ns);
    fprintf(stderr,"=============================\n");
    fprintf(stderr,"Dettagli: %s\n",DETAIL_PATH);
    fprintf(stderr,"Per mandare:\n");
    fprintf(stderr,"  cat %s\n",DETAIL_PATH);
    fprintf(stderr,"=============================\n");

    fprintf(g_det,"\n=== SUMMARY ===\n");
    fprintf(g_det,"mgr=%s ptrs=%d pos=%d movers=%d/%d\n",
            mgr?"yes":"no",n_mgr_ptrs,elem_with_pos,movers,ns);

    fclose(g_det);
    free(sbuf); free(heap); free(mp); free(snaps);
    return 0;
}
