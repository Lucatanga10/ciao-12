'use strict';
/*
 * ojbs pawn_scan.js — Frida heap scanner
 * Scansiona TUTTA la memoria heap del processo per trovare oggetti
 * che riferiscono il PlayerController. Questi sono probabilmente il pawn.
 *
 * Uso:
 *   frida -U -n com.epicgames.fortnite -l pawn_scan.js
 *
 * Ridireziona l'output:
 *   frida -U -n com.epicgames.fortnite -l pawn_scan.js 2>&1 | tee /data/local/tmp/ojbs/frida_out.txt
 */

var MODULE = 'libUnreal.so';
var GWORLD_RVA = 0x19cec360;

function rp(a) { try { return a.readPointer(); } catch (e) { return ptr(0); } }
function rd(a) { try { return a.readDouble(); } catch (e) { return NaN; } }
function rf(a) { try { return a.readFloat(); } catch (e) { return NaN; } }
function ru32(a) { try { return a.readU32(); } catch (e) { return 0; } }

function plaus(p) {
    return !p.isNull()
        && p.compare(ptr('0x100000')) > 0
        && p.compare(ptr('0x7fffffffffff')) < 0;
}

function v3s(x, y, z) {
    return '(' + x.toFixed(1) + ', ' + y.toFixed(1) + ', ' + z.toFixed(1) + ')';
}

function ptrToPattern(p) {
    var buf = Memory.alloc(8);
    buf.writePointer(p);
    var hex = [];
    for (var i = 0; i < 8; i++)
        hex.push(('0' + buf.add(i).readU8().toString(16)).slice(-2));
    return hex.join(' ');
}

function probePosition(base, label) {
    var rc_offs = [0x100, 0x110, 0x120, 0x130, 0x140, 0x150,
                   0x160, 0x168, 0x180, 0x198, 0x1A0, 0x1B0];
    var pos_offs = [0x0F0, 0x100, 0x110, 0x120, 0x130, 0x140,
                    0x150, 0x160, 0x170, 0x1D0, 0x1E0, 0x200];
    var found = 0;

    for (var ri = 0; ri < rc_offs.length; ri++) {
        var rc = rp(base.add(rc_offs[ri]));
        if (!plaus(rc)) continue;

        for (var pi = 0; pi < pos_offs.length; pi++) {
            var po = pos_offs[pi];
            /* doubles */
            var x = rd(rc.add(po));
            var y = rd(rc.add(po + 8));
            var z = rd(rc.add(po + 16));
            var m = Math.sqrt(x * x + y * y + z * z);
            var nz = (Math.abs(x) > 1 ? 1 : 0)
                   + (Math.abs(y) > 1 ? 1 : 0)
                   + (Math.abs(z) > 1 ? 1 : 0);
            if (isFinite(m) && m > 100 && m < 2e7 && nz >= 2) {
                console.log('  ' + label + ' RC+0x' + rc_offs[ri].toString(16)
                    + ' dbl@+0x' + po.toString(16) + ': '
                    + v3s(x, y, z) + ' mag=' + m.toFixed(0));
                found++;
            }
            /* floats */
            var fx = rf(rc.add(po));
            var fy = rf(rc.add(po + 4));
            var fz = rf(rc.add(po + 8));
            m = Math.sqrt(fx * fx + fy * fy + fz * fz);
            nz = (Math.abs(fx) > 1 ? 1 : 0)
               + (Math.abs(fy) > 1 ? 1 : 0)
               + (Math.abs(fz) > 1 ? 1 : 0);
            if (isFinite(m) && m > 100 && m < 2e7 && nz >= 2) {
                console.log('  ' + label + ' RC+0x' + rc_offs[ri].toString(16)
                    + ' flt@+0x' + po.toString(16) + ': '
                    + v3s(fx, fy, fz) + ' mag=' + m.toFixed(0));
                found++;
            }
        }
    }
    return found;
}

function hexRow(base, off, len) {
    var s = '+' + ('000' + off.toString(16)).slice(-3) + ': ';
    try {
        for (var i = 0; i < len; i++) {
            s += ('0' + base.add(off + i).readU8().toString(16)).slice(-2);
            if (i % 8 === 7) s += ' ';
        }
    } catch (e) {
        s += '(unreadable)';
    }
    return s;
}

function main() {
    console.log('=== ojbs Frida pawn scan ===');
    console.log('Time: ' + new Date().toISOString());

    var mod = Process.findModuleByName(MODULE);
    if (!mod) {
        console.log('[!] ' + MODULE + ' non trovato');
        return;
    }
    console.log('[*] ' + MODULE + ' base=' + mod.base
        + ' size=0x' + mod.size.toString(16));

    /* --- Phase 1: chain walk --- */
    console.log('\n=== Phase 1: Chain ===');

    var world = rp(mod.base.add(GWORLD_RVA));
    console.log('GWorld = ' + world);
    if (world.isNull()) {
        console.log('[!] GWorld NULL — devi essere in partita');
        return;
    }

    var gi = rp(world.add(0x170));
    console.log('GI = ' + gi);

    var lp_data = rp(gi.add(0x168));
    var lp_num = ru32(gi.add(0x170));
    console.log('LP data=' + lp_data + ' num=' + lp_num);

    var lp0 = rp(lp_data);
    console.log('LP[0] = ' + lp0);

    var pc = rp(lp0.add(0x20));
    console.log('PC (LP+0x20) = ' + pc);

    /* validate PC: should have PCM at +0x338 */
    var pcm = rp(pc.add(0x338));
    if (!plaus(pcm)) {
        console.log('[*] PCM non valido a PC+0x338, cerco...');
        for (var o = 0x0; o <= 0x400; o += 8) {
            var c = rp(lp0.add(o));
            if (!plaus(c)) continue;
            var t = rp(c.add(0x338));
            if (plaus(t)) {
                /* check FOV at t+0x15B0 */
                var fov = rf(t.add(0x15B0));
                if (fov > 30 && fov < 150) {
                    pc = c;
                    pcm = t;
                    console.log('PC trovato a LP+0x' + o.toString(16)
                        + ' = ' + pc + ' PCM=' + pcm + ' fov=' + fov.toFixed(1));
                    break;
                }
            }
        }
    }

    var pawn_h_lo = ru32(pc.add(0x80));
    var pawn_h_hi = ru32(pc.add(0x84));
    console.log('Pawn handle = 0x' + pawn_h_hi.toString(16)
        + pawn_h_lo.toString(16));
    console.log('PCM = ' + pcm);

    var gs = rp(world.add(0x270));
    console.log('GS = ' + gs);

    var pa_data = ptr(0), pa_num = 0;
    if (plaus(gs)) {
        pa_data = rp(gs.add(0x138));
        pa_num = ru32(gs.add(0x140));
        console.log('PA data=' + pa_data + ' num=' + pa_num);
    }

    /* --- Phase 2: heap scan for PC address --- */
    console.log('\n=== Phase 2: Heap scan per ' + pc + ' ===');
    var pattern = ptrToPattern(pc);
    console.log('Pattern: ' + pattern);

    /* collect known object addresses to filter */
    var known = {};
    known[world.toString()] = 'World';
    known[gi.toString()] = 'GI';
    known[lp0.toString()] = 'LP';
    known[pc.toString()] = 'PC';
    known[pcm.toString()] = 'PCM';
    known[gs.toString()] = 'GS';

    for (var i = 0; i < Math.min(pa_num, 60); i++) {
        var ps = rp(pa_data.add(i * 8));
        if (plaus(ps)) known[ps.toString()] = 'PS' + i;
    }

    var ranges = Process.enumerateRanges('r--');
    var heap_ranges = [];
    var total_mb = 0;

    ranges.forEach(function (r) {
        /* skip file-backed executable pages (libraries) */
        if (r.file && r.file.path && r.protection.indexOf('x') >= 0) return;
        /* skip tiny ranges */
        if (r.size < 4096) return;
        heap_ranges.push(r);
        total_mb += r.size;
    });

    console.log('Ranges: ' + heap_ranges.length
        + ' (' + (total_mb / 1048576).toFixed(0) + ' MB)');

    var hits = [];
    var prog = 0;

    heap_ranges.forEach(function (r) {
        try {
            var ms = Memory.scanSync(r.base, r.size, pattern);
            ms.forEach(function (m) { hits.push(m.address); });
        } catch (e) { /* unreadable page, skip */ }
        prog += r.size;
        if ((prog % (256 * 1048576)) < r.size)
            console.log('  scanned ' + (prog / 1048576).toFixed(0) + ' MB...');
    });

    console.log('Scan completo: ' + hits.length + ' hit');

    /* --- Phase 3: analyze --- */
    console.log('\n=== Phase 3: Analisi ===');

    var unknown = [];

    hits.forEach(function (addr) {
        /* check if inside a known object */
        var is_known = false;
        var kname = '';
        var koff = 0;
        var keys = Object.keys(known);
        for (var ki = 0; ki < keys.length; ki++) {
            var kp = ptr(keys[ki]);
            var diff = addr.sub(kp);
            if (diff.compare(ptr(0)) >= 0 && diff.compare(ptr(0x2000)) < 0) {
                is_known = true;
                kname = known[keys[ki]];
                koff = diff.toInt32();
                break;
            }
        }

        if (is_known) {
            console.log('[KNOWN] ' + addr + ' in '
                + kname + '+0x' + koff.toString(16));
        } else {
            unknown.push(addr);
        }
    });

    console.log('\nUnknown hits: ' + unknown.length);

    unknown.forEach(function (addr, idx) {
        console.log('\n--- Unknown hit #' + idx + ': ' + addr + ' ---');

        /* scan backward for vtable (UObject start) */
        var obj = ptr(0);
        var pc_ref_off = 0;

        for (var back = 0; back <= 0x600; back += 8) {
            var base = addr.sub(back);
            var vt = rp(base);
            if (vt.compare(mod.base) >= 0
                && vt.compare(mod.base.add(mod.size)) < 0) {
                /* looks like a UObject — check index field */
                var idx32 = ru32(base.add(0x0C));
                if (idx32 > 0 && idx32 < 10000000) {
                    obj = base;
                    pc_ref_off = back;
                    break;
                }
            }
        }

        if (obj.isNull()) {
            console.log('  no UObject found within 0x600 backward');
            return;
        }

        console.log('  UObject: ' + obj + ' PC_ref_at=+0x'
            + pc_ref_off.toString(16)
            + ' idx=' + ru32(obj.add(0x0C)));

        /* hex dump first 0x200 bytes */
        for (var row = 0; row < 0x200; row += 32) {
            console.log('  ' + hexRow(obj, row, 32));
        }

        /* probe positions */
        var pcount = probePosition(obj, 'OBJ');

        /* also check if this object itself has position doubles
           inline (not via RC) */
        console.log('  Inline position scan:');
        for (var ioff = 0x80; ioff + 24 <= 0x600; ioff += 8) {
            var ix = rd(obj.add(ioff));
            var iy = rd(obj.add(ioff + 8));
            var iz = rd(obj.add(ioff + 16));
            var im = Math.sqrt(ix * ix + iy * iy + iz * iz);
            var inz = (Math.abs(ix) > 1 ? 1 : 0)
                    + (Math.abs(iy) > 1 ? 1 : 0)
                    + (Math.abs(iz) > 1 ? 1 : 0);
            if (isFinite(im) && im > 100 && im < 2e7 && inz >= 2) {
                console.log('    +0x' + ioff.toString(16)
                    + ' dbl ' + v3s(ix, iy, iz) + ' mag=' + im.toFixed(0));
            }
        }

        if (pcount === 0) {
            console.log('  (nessuna posizione trovata)');
        }
    });

    /* --- Phase 4: scan PC+0x0..0xC00 for the pawn object --- */
    console.log('\n=== Phase 4: PC field scan 0x0..0xC00 ===');
    var pawn_cands = [];
    try {
        for (var poff = 0; poff + 8 <= 0xC00; poff += 8) {
            var cand = rp(pc.add(poff));
            if (cand.isNull()) continue;
            if (!plaus(cand)) continue;
            if (cand.equals(pc) || cand.equals(pcm)) continue;
            if (cand.compare(mod.base) >= 0
                && cand.compare(mod.base.add(mod.size)) < 0) continue;

            /* check UObject */
            var vt = rp(cand);
            if (vt.compare(mod.base) < 0
                || vt.compare(mod.base.add(mod.size)) >= 0)
                continue;
            var ci = ru32(cand.add(0x0C));
            if (ci === 0 || ci >= 10000000) continue;

            console.log('PC+0x' + poff.toString(16) + ' -> ' + cand
                + ' idx=' + ci);

            /* probe for position */
            var pp = probePosition(cand, 'PC+0x' + poff.toString(16));
            if (pp > 0) pawn_cands.push({ off: poff, addr: cand, pp: pp });
        }
    } catch (e) {
        console.log('  (read error: ' + e.message + ')');
    }
    console.log('PC scan: ' + pawn_cands.length + ' candidates with position');

    /* --- Phase 5: PC+0x3d0 deep analysis --- */
    var pawn_guess = rp(pc.add(0x3d0));
    if (plaus(pawn_guess)) {
        console.log('\n=== Phase 5: Deep analysis PC+0x3d0 = '
            + pawn_guess + ' ===');
        /* full hex dump 0x400 bytes */
        for (var r2 = 0; r2 < 0x400; r2 += 32) {
            console.log('  ' + hexRow(pawn_guess, r2, 32));
        }
        /* scan ALL ptr fields for objects with position */
        console.log('  Pointer fields:');
        for (var f = 0; f + 8 <= 0x400; f += 8) {
            var fp = rp(pawn_guess.add(f));
            if (!plaus(fp)) continue;
            if (fp.compare(mod.base) >= 0
                && fp.compare(mod.base.add(mod.size)) < 0) continue;
            console.log('    +0x' + f.toString(16) + ' = ' + fp);
        }
    }

    /* --- Phase 6: second snapshot for diff --- */
    console.log('\n=== Phase 6: Diff (aspetto 2 secondi, MUOVITI!) ===');

    /* read first snapshot of unknown hits */
    var snap1 = [];
    unknown.forEach(function (addr) {
        for (var back = 0; back <= 0x600; back += 8) {
            var base = addr.sub(back);
            var vt = rp(base);
            if (vt.compare(mod.base) >= 0
                && vt.compare(mod.base.add(mod.size)) < 0) {
                var idx32 = ru32(base.add(0x0C));
                if (idx32 > 0 && idx32 < 10000000) {
                    try {
                        snap1.push({
                            obj: base,
                            data: base.readByteArray(0x400)
                        });
                    } catch (e) {}
                    break;
                }
            }
        }
    });

    /* also snapshot the PC+0x3d0 object and all RC pointers from it */
    if (plaus(pawn_guess)) {
        try {
            snap1.push({
                obj: pawn_guess,
                data: pawn_guess.readByteArray(0x400)
            });
            /* snapshot RCs */
            var rc_offs = [0x100, 0x130, 0x150, 0x1B0];
            rc_offs.forEach(function (rco) {
                var rc = rp(pawn_guess.add(rco));
                if (plaus(rc)) {
                    try {
                        snap1.push({
                            obj: rc,
                            data: rc.readByteArray(0x300)
                        });
                    } catch (e) {}
                }
            });
        } catch (e) {}
    }

    Thread.sleep(2);

    /* read second snapshot */
    console.log('  Diff risultati:');
    var movers = 0;
    snap1.forEach(function (s) {
        try {
            var data2 = s.obj.readByteArray(s.data.byteLength);
            var a1 = new Uint8Array(s.data);
            var a2 = new Uint8Array(data2);
            var changes = 0;
            var first_off = -1;
            for (var bi = 0; bi < a1.length; bi++) {
                if (a1[bi] !== a2[bi]) {
                    changes++;
                    if (first_off < 0) first_off = bi;
                }
            }
            if (changes > 0) {
                movers++;
                console.log('  MOVED: ' + s.obj + ' changes=' + changes
                    + ' first_at=+0x' + first_off.toString(16));
                /* read position doubles at changing region */
                for (var d = Math.max(0, first_off - 24);
                     d + 24 <= s.data.byteLength; d += 8) {
                    var dx = rd(s.obj.add(d));
                    var dy = rd(s.obj.add(d + 8));
                    var dz = rd(s.obj.add(d + 16));
                    var dm = Math.sqrt(dx * dx + dy * dy + dz * dz);
                    var dnz = (Math.abs(dx) > 1 ? 1 : 0)
                            + (Math.abs(dy) > 1 ? 1 : 0)
                            + (Math.abs(dz) > 1 ? 1 : 0);
                    if (isFinite(dm) && dm > 100 && dm < 2e7 && dnz >= 2) {
                        console.log('    +0x' + d.toString(16)
                            + ' dbl ' + v3s(dx, dy, dz));
                    }
                }
            }
        } catch (e) {}
    });
    console.log('  Movers: ' + movers + '/' + snap1.length);

    console.log('\n=== Scan completo ===');
}

setTimeout(main, 500);
