/*
 * ojbs heapscan v6d — multi-source actor scan
 *
 * Discovers ALL TArray candidates from UWorld children,
 * scores each by vtable diversity, probes actors from
 * the top sources for position data, diffs for movement.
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

/* M1 candidate storage */
typedef struct {
    uint64_t parent;
    int world_off;
    int arr_off;
    uint64_t arr_data;
    uint32_t arr_cnt;
} m1_cand_t;

#define MAX_M1 60

/* Diversity scorer: returns unique vtable count for a TArray */
static int score_diversity(uint64_t arr_data, uint32_t cnt, reg_t *mp, int nmp) {
    int sn = cnt > 200 ? 200 : (int)cnt;
    uint64_t *sp = calloc(sn, 8);
    if (!mr(arr_data, sp, sn * 8)) { free(sp); return 0; }

    uint64_t uv[100]; int nuv = 0;
    for (int i = 0; i < sn; i++) {
        if (!pp(sp[i])) continue;
        uint64_t vt = 0;
        if (!rp(sp[i], &vt) || !in_mp(vt, mp, nmp)) continue;
        bool dup = false;
        for (int v = 0; v < nuv; v++) if (uv[v] == vt) { dup = true; break; }
        if (!dup && nuv < 100) uv[nuv++] = vt;
    }
    free(sp);
    return nuv;
}

/* Probe actors in a TArray for positions, diff for movement.
   Returns number of movers found. */
static int probe_array(const char *label, uint64_t arr_data, uint32_t arr_cnt,
                       reg_t *mp, int nmp)
{
    uint32_t cnt = arr_cnt;
    if (cnt > MAX_ACTORS) cnt = MAX_ACTORS;

    uint64_t *actors = calloc(cnt, 8);
    uint64_t *vtabs = calloc(cnt, 8);
    mr(arr_data, actors, cnt * 8);

    int valid = 0, null_ct = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        if (!pp(actors[i])) { null_ct++; vtabs[i] = 0; continue; }
        uint64_t vt = 0;
        if (rp(actors[i], &vt) && in_mp(vt, mp, nmp)) {
            vtabs[i] = vt; valid++;
        } else { vtabs[i] = 0; null_ct++; }
    }

    fprintf(stderr, "  [%s] valid=%d null=%d\n", label, valid, null_ct);
    fprintf(g_det, "\n=== SOURCE: %s ===\nvalid=%d null=%d\n", label, valid, null_ct);

    /* group by vtable */
    grp_t *groups = calloc(MAX_GROUPS, sizeof(grp_t));
    int ngroups = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        if (!vtabs[i]) continue;
        int f = -1;
        for (int g = 0; g < ngroups; g++)
            if (groups[g].vt == vtabs[i]) { f = g; break; }
        if (f >= 0) groups[f].count++;
        else if (ngroups < MAX_GROUPS) {
            groups[ngroups] = (grp_t){vtabs[i], 1, (int)i};
            ngroups++;
        }
    }
    for (int i = 0; i < ngroups - 1; i++)
        for (int j = i + 1; j < ngroups; j++)
            if (groups[j].count > groups[i].count) {
                grp_t t = groups[i]; groups[i] = groups[j]; groups[j] = t;
            }

    fprintf(g_det, "Groups: %d\n", ngroups);
    for (int g = 0; g < ngroups && g < 20; g++)
        fprintf(g_det, "  G%d: vt=0x%llx cnt=%d\n", g,
                (unsigned long long)groups[g].vt, groups[g].count);

    /* probe for positions */
    #define ABUF_SZ  0x300
    #define SBUF_SZ  0x400
    #define MAX_SUBS 15

    typedef struct {
        int grp;
        uint64_t actor;
        int direct_hits;
        pos_t direct[20];
        int nsubs;
        struct { uint64_t addr; int aoff; int nhits; pos_t hits[10]; } subs[MAX_SUBS];
    } probe_t;

    int max_probes = valid > 500 ? 500 : valid;
    probe_t *probes = calloc(max_probes, sizeof(probe_t));
    int nprobes = 0;
    int groups_with_pos = 0;

    for (int g = 0; g < ngroups && g < 60; g++) {
        int gpos = 0, probed = 0;
        for (uint32_t i = 0; i < cnt && probed < PROBE_PER_GRP && nprobes < max_probes; i++) {
            if (vtabs[i] != groups[g].vt) continue;
            probed++;

            probe_t *pr = &probes[nprobes];
            pr->grp = g;
            pr->actor = actors[i];

            uint8_t abuf[ABUF_SZ];
            if (!mr(actors[i], abuf, ABUF_SZ)) continue;

            pr->direct_hits = scan_pos(abuf, ABUF_SZ, pr->direct, 20, true);

            pr->nsubs = 0;
            for (int off = 0x80; off + 8 <= ABUF_SZ && pr->nsubs < MAX_SUBS; off += 8) {
                uint64_t sub;
                memcpy(&sub, abuf + off, 8);
                if (!pp(sub) || in_mp(sub, mp, nmp) || sub == actors[i]) continue;

                bool dup = false;
                for (int s = 0; s < pr->nsubs; s++) if (pr->subs[s].addr == sub) { dup = true; break; }
                if (dup) continue;

                uint8_t sbuf[SBUF_SZ];
                if (!mr(sub, sbuf, SBUF_SZ)) continue;

                pos_t shits[10];
                int sn = scan_pos(sbuf, SBUF_SZ, shits, 10, true);
                if (sn > 0) {
                    int si = pr->nsubs++;
                    pr->subs[si].addr = sub;
                    pr->subs[si].aoff = off;
                    pr->subs[si].nhits = sn;
                    memcpy(pr->subs[si].hits, shits, sn * sizeof(pos_t));
                }
            }

            if (pr->direct_hits > 0 || pr->nsubs > 0) gpos++;
            nprobes++;
        }
        if (gpos > 0) {
            groups_with_pos++;
            fprintf(g_det, "G%d vt=0x%llx cnt=%d pos=%d/%d\n",
                    g, (unsigned long long)groups[g].vt, groups[g].count, gpos, probed);
        }
    }

    fprintf(stderr, "  [%s] groups=%d with_pos=%d probed=%d\n",
            label, ngroups, groups_with_pos, nprobes);

    /* diff for movement (5 sec) */
    fprintf(stderr, "  [%s] diffing (5s)...\n", label);
    sleep(5);

    int movers = 0;
    for (int p = 0; p < nprobes; p++) {
        probe_t *pr = &probes[p];
        if (pr->direct_hits == 0 && pr->nsubs == 0) continue;

        bool moved = false;

        if (pr->direct_hits > 0) {
            uint8_t abuf[ABUF_SZ];
            if (mr(pr->actor, abuf, ABUF_SZ)) {
                for (int h = 0; h < pr->direct_hits; h++) {
                    pos_t *op = &pr->direct[h];
                    double nx, ny, nz;
                    if (op->is_dbl) {
                        memcpy(&nx, abuf + op->off, 8);
                        memcpy(&ny, abuf + op->off + 8, 8);
                        memcpy(&nz, abuf + op->off + 16, 8);
                    } else {
                        float fx, fy, fz;
                        memcpy(&fx, abuf + op->off, 4);
                        memcpy(&fy, abuf + op->off + 4, 4);
                        memcpy(&fz, abuf + op->off + 8, 4);
                        nx = fx; ny = fy; nz = fz;
                    }
                    double d = fabs(nx - op->x) + fabs(ny - op->y) + fabs(nz - op->z);
                    if (d > 1.0) {
                        moved = true;
                        fprintf(g_det, "MOVED direct G%d actor=0x%llx +0x%x: "
                                "(%.1f,%.1f,%.1f)->(%.1f,%.1f,%.1f) d=%.1f\n",
                                pr->grp, (unsigned long long)pr->actor, op->off,
                                op->x, op->y, op->z, nx, ny, nz, d);
                    }
                }
            }
        }

        for (int s = 0; s < pr->nsubs; s++) {
            uint8_t sbuf[SBUF_SZ];
            if (!mr(pr->subs[s].addr, sbuf, SBUF_SZ)) continue;
            for (int h = 0; h < pr->subs[s].nhits; h++) {
                pos_t *op = &pr->subs[s].hits[h];
                double nx, ny, nz;
                if (op->is_dbl) {
                    memcpy(&nx, sbuf + op->off, 8);
                    memcpy(&ny, sbuf + op->off + 8, 8);
                    memcpy(&nz, sbuf + op->off + 16, 8);
                } else {
                    float fx, fy, fz;
                    memcpy(&fx, sbuf + op->off, 4);
                    memcpy(&fy, sbuf + op->off + 4, 4);
                    memcpy(&fz, sbuf + op->off + 8, 4);
                    nx = fx; ny = fy; nz = fz;
                }
                double d = fabs(nx - op->x) + fabs(ny - op->y) + fabs(nz - op->z);
                if (d > 1.0) {
                    moved = true;
                    fprintf(g_det, "MOVED sub G%d actor=0x%llx sub=0x%llx(+0x%x) +0x%x: "
                            "(%.1f,%.1f,%.1f)->(%.1f,%.1f,%.1f) d=%.1f\n",
                            pr->grp, (unsigned long long)pr->actor,
                            (unsigned long long)pr->subs[s].addr, pr->subs[s].aoff,
                            op->off, op->x, op->y, op->z, nx, ny, nz, d);
                }
            }
        }

        if (moved) {
            movers++;
            fprintf(stderr, "  *** MOVER: G%d actor=0x%llx vt=0x%llx (cnt=%d)\n",
                    pr->grp, (unsigned long long)pr->actor,
                    (unsigned long long)groups[pr->grp].vt, groups[pr->grp].count);
        }
    }

    fprintf(stderr, "  [%s] MOVERS: %d\n", label, movers);
    fprintf(g_det, "MOVERS: %d\n", movers);

    free(actors); free(vtabs); free(groups); free(probes);
    return movers;
}

/* ========== main ========== */
int main(void)
{
    fprintf(stderr, "=== ojbs heapscan v6d — multi-source ===\n\n");
    fprintf(stderr, "DEVI ESSERE IN PARTITA e MUOVERTI TANTO!\n");
    fprintf(stderr, "Corri, salta, gira la visuale — NON stare fermo!\n");
    fprintf(stderr, "Lo scanner parte tra %d secondi...\n\n", DELAY_SEC);
    for (int s = DELAY_SEC; s > 0; s--) { fprintf(stderr, "\r  %d...  ", s); fflush(stderr); sleep(1); }
    fprintf(stderr, "\r  VIA!    \n\n");

    g_pid = find_pid("com.epicgames.fortnite");
    if (!g_pid) { fprintf(stderr, "[!] Fortnite non trovato\n"); return 1; }

    uint64_t mb = 0, msz = 0;
    if (!find_module(MODULE_NAME, &mb, &msz)) { fprintf(stderr, "[!] modulo non trovato\n"); return 1; }

    reg_t mpage[MAX_MOD_PAGES];
    int nmp = collect_mod_pages(MODULE_NAME, mpage, MAX_MOD_PAGES);

    g_det = fopen(DETAIL_PATH, "w");
    if (!g_det) { fprintf(stderr, "[!] no file\n"); return 1; }
    fprintf(g_det, "=== heapscan v6d multi-source ===\nPID:%d\n\n", g_pid);

    /* ---- chain walk ---- */
    uint64_t world = 0; rp(mb + GWORLD_RVA, &world);
    if (!world) { fprintf(stderr, "[!] GWorld NULL — sei in partita?\n"); fclose(g_det); return 1; }

    uint64_t gi = 0; rp(world + 0x170, &gi);
    uint64_t lpd = 0; if (gi) rp(gi + 0x168, &lpd);
    uint64_t lp0 = 0; if (lpd) rp(lpd, &lp0);
    uint64_t pc = 0;  if (lp0) rp(lp0 + 0x20, &pc);
    uint64_t pcm = 0; if (pc) rp(pc + 0x338, &pcm);
    if (pcm && pp(pcm)) { float f = 0; rf(pcm + 0x15B0, &f); if (f < 30 || f > 150) pcm = 0; }

    fprintf(stderr, "world=0x%llx pc=0x%llx pcm=0x%llx\n",
            (unsigned long long)world, (unsigned long long)pc, (unsigned long long)pcm);
    fprintf(g_det, "world=0x%llx pc=0x%llx pcm=0x%llx\n\n",
            (unsigned long long)world, (unsigned long long)pc, (unsigned long long)pcm);

    /* ---- dump PC hex for pawn search ---- */
    if (pc) {
        uint8_t pcbuf[0x600];
        if (mr(pc, pcbuf, 0x600)) {
            fprintf(g_det, "--- PC hex (0x600) ---\n");
            for (int r = 0; r < 0x600 / 32; r++) hexline(g_det, pcbuf, r * 32);
            fprintf(g_det, "\n");

            fprintf(g_det, "--- PC pointer survey ---\n");
            for (int off = 0; off + 8 <= 0x600; off += 8) {
                uint64_t v;
                memcpy(&v, pcbuf + off, 8);
                if (!pp(v)) continue;
                uint64_t vt = 0;
                bool rok = rp(v, &vt);
                bool mod = rok && in_mp(vt, mpage, nmp);
                fprintf(g_det, "  PC+0x%03x: 0x%llx vt=%s\n",
                        off, (unsigned long long)v, mod ? "mod" : (rok ? "heap" : "fail"));
            }
            fprintf(g_det, "\n");
        }
    }

    /* ---- read UWorld, find ALL M1 candidates ---- */
    uint8_t world_buf[0x800];
    if (!mr(world, world_buf, 0x800)) {
        fprintf(stderr, "[!] can't read UWorld\n"); fclose(g_det); return 1;
    }

    m1_cand_t m1[MAX_M1];
    int nm1 = 0;

    fprintf(g_det, "--- M1 CANDIDATES ---\n");
    for (uint32_t wo = 0; wo + 8 <= 0x600; wo += 8) {
        uint64_t cand;
        memcpy(&cand, world_buf + wo, 8);
        if (!pp(cand)) continue;

        uint8_t lbuf[0x600];
        if (!mr(cand, lbuf, 0x600)) continue;

        for (int ao = 0; ao + 16 <= 0x600; ao += 8) {
            uint64_t dptr; uint32_t cnt, cap;
            memcpy(&dptr, lbuf + ao, 8);
            memcpy(&cnt, lbuf + ao + 8, 4);
            memcpy(&cap, lbuf + ao + 12, 4);
            if (!pp(dptr) || cnt < 10 || cnt > 50000 || cap < cnt || cap > 100000) continue;

            uint64_t elems[5];
            if (!mr(dptr, elems, 40)) continue;
            int v = 0;
            for (int j = 0; j < 5; j++) if (pp(elems[j])) v++;
            if (v < 3) continue;

            fprintf(g_det, "  world+0x%x->0x%llx arr+0x%x cnt=%u cap=%u val=%d/5\n",
                    wo, (unsigned long long)cand, ao, cnt, cap, v);

            if (nm1 < MAX_M1) {
                m1[nm1++] = (m1_cand_t){cand, (int)wo, ao, dptr, cnt};
            }
        }
    }
    fprintf(g_det, "Total M1 candidates: %d\n\n", nm1);
    fprintf(stderr, "\nFound %d TArray candidates across %d UWorld children\n", nm1,
            /* count unique parents */ ({
                int up=0; uint64_t seen[20];
                for(int i=0;i<nm1&&up<20;i++){
                    bool f=false;
                    for(int j=0;j<up;j++) if(seen[j]==m1[i].parent){f=true;break;}
                    if(!f) seen[up++]=m1[i].parent;
                }
                up;
            }));

    if (nm1 == 0) {
        fprintf(stderr, "[!] no TArray candidates found\n");
        fclose(g_det); return 1;
    }

    /* ---- group candidates by parent, pick best per parent by diversity ---- */
    typedef struct {
        uint64_t parent;
        int world_off;
        int best_arr_off;
        uint64_t best_arr_data;
        uint32_t best_arr_cnt;
        int best_diversity;
    } source_t;

    source_t sources[20]; int nsrc = 0;

    for (int i = 0; i < nm1; i++) {
        int si = -1;
        for (int s = 0; s < nsrc; s++)
            if (sources[s].parent == m1[i].parent) { si = s; break; }
        if (si < 0 && nsrc < 20) {
            si = nsrc++;
            sources[si] = (source_t){m1[i].parent, m1[i].world_off, 0, 0, 0, 0};
        }
        if (si < 0) continue;

        int div = score_diversity(m1[i].arr_data, m1[i].arr_cnt, mpage, nmp);
        fprintf(g_det, "  world+0x%x arr+0x%x cnt=%u diversity=%d\n",
                m1[i].world_off, m1[i].arr_off, m1[i].arr_cnt, div);

        if (div > sources[si].best_diversity ||
            (div == sources[si].best_diversity && m1[i].arr_cnt > sources[si].best_arr_cnt)) {
            sources[si].best_arr_off = m1[i].arr_off;
            sources[si].best_arr_data = m1[i].arr_data;
            sources[si].best_arr_cnt = m1[i].arr_cnt;
            sources[si].best_diversity = div;
        }
    }

    /* sort sources by diversity descending */
    for (int i = 0; i < nsrc - 1; i++)
        for (int j = i + 1; j < nsrc; j++)
            if (sources[j].best_diversity > sources[i].best_diversity) {
                source_t t = sources[i]; sources[i] = sources[j]; sources[j] = t;
            }

    fprintf(stderr, "\n--- Sources (by diversity) ---\n");
    fprintf(g_det, "\n--- SOURCES RANKED ---\n");
    for (int s = 0; s < nsrc; s++) {
        fprintf(stderr, "  S%d: world+0x%x arr+0x%x cnt=%u div=%d\n",
                s, sources[s].world_off, sources[s].best_arr_off,
                sources[s].best_arr_cnt, sources[s].best_diversity);
        fprintf(g_det, "S%d: parent=0x%llx world+0x%x arr+0x%x cnt=%u div=%d\n",
                s, (unsigned long long)sources[s].parent, sources[s].world_off,
                sources[s].best_arr_off, sources[s].best_arr_cnt,
                sources[s].best_diversity);
    }

    /* ---- probe top 3 sources ---- */
    int total_movers = 0;
    int probed_sources = 0;

    for (int s = 0; s < nsrc && probed_sources < 3; s++) {
        if (sources[s].best_diversity < 2) {
            fprintf(stderr, "  S%d: diversity=%d, skipping\n", s, sources[s].best_diversity);
            continue;
        }
        probed_sources++;

        char label[64];
        snprintf(label, sizeof(label), "S%d:w+0x%x/a+0x%x(d=%d)",
                 s, sources[s].world_off, sources[s].best_arr_off,
                 sources[s].best_diversity);

        fprintf(stderr, "\n--- Probing %s cnt=%u ---\n", label, sources[s].best_arr_cnt);

        int m = probe_array(label, sources[s].best_arr_data, sources[s].best_arr_cnt,
                            mpage, nmp);
        total_movers += m;
    }

    /* if no high-diversity source found, try the largest one anyway */
    if (probed_sources == 0 && nsrc > 0) {
        fprintf(stderr, "\nNo diverse sources, trying largest...\n");
        /* find largest by count */
        int best = 0;
        for (int s = 1; s < nsrc; s++)
            if (sources[s].best_arr_cnt > sources[best].best_arr_cnt) best = s;

        char label[64];
        snprintf(label, sizeof(label), "fallback:w+0x%x/a+0x%x",
                 sources[best].world_off, sources[best].best_arr_off);

        int m = probe_array(label, sources[best].best_arr_data, sources[best].best_arr_cnt,
                            mpage, nmp);
        total_movers += m;
    }

    /* ---- summary ---- */
    fprintf(stderr, "\n=============================\n");
    fprintf(stderr, "=== RISULTATO ===\n");
    fprintf(stderr, "Sources found: %d (probed: %d)\n", nsrc, probed_sources);
    fprintf(stderr, "TOTAL MOVERS: %d\n", total_movers);
    fprintf(stderr, "=============================\n");
    fprintf(stderr, "Dettagli: %s\n", DETAIL_PATH);
    fprintf(stderr, "Per mandare:\n");
    fprintf(stderr, "  cat %s\n", DETAIL_PATH);
    fprintf(stderr, "=============================\n");

    fprintf(g_det, "\n--- SUMMARY ---\n");
    fprintf(g_det, "sources=%d probed=%d total_movers=%d\n",
            nsrc, probed_sources, total_movers);

    fclose(g_det);
    return 0;
}
