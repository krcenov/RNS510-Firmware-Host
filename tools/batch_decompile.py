# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
# Decompile the extracted classes package by package (Vineflower holds a whole
# run in memory and writes at the end), appending each batch's result to
# progress.txt. Re-running skips batches already finished.
import os, shutil, subprocess, sys, time, collections
S = sys.argv[1]
CLS, SRC, TMP = os.path.join(S, "classes"), os.path.join(S, "src"), os.path.join(S, "batch_tmp")
JAR = os.path.join(S, "..", "vineflower", "vineflower-1.12.0.jar")
PROG = os.path.join(S, "progress.txt")
files = []
for root, _, fs in os.walk(CLS):
    for f in fs:
        files.append(os.path.relpath(os.path.join(root, f), CLS).replace("\\", "/"))
def key(rel, depth):
    return "/".join(rel.split("/")[:depth])
# split groups until each holds at most LIMIT classes (inner classes stay with their outer class: same folder)
LIMIT = 1500
groups = {"": files}
done_split = False
depth = 0
while not done_split:
    done_split = True; new = {}
    for g, fl in groups.items():
        if len(fl) > LIMIT and any(f.count("/") > g.count("/") + (1 if g else 0) for f in fl):
            d = (g.count("/") + 2) if g else 1
            sub = collections.defaultdict(list)
            for f in fl:
                parts = f.split("/")
                sub["/".join(parts[:min(d, len(parts) - 1)]) or "(root)"].append(f)
            if len(sub) > 1:
                new.update(sub); done_split = False; continue
        new[g] = fl
    groups = new
# the speech dialogues (huge generated methods) in chunks of CHUNK classes
CHUNK = 150
SMALL = 40   # after chunk 3 the generated dialogues need smaller chunks
for g in [g for g in list(groups) if g.startswith("vdo/rns/speech")]:
    fl = sorted(groups.pop(g))
    first = fl[:4 * CHUNK]
    for k in range(0, len(first), CHUNK):
        groups["%s#%d" % (g, k // CHUNK)] = first[k:k + CHUNK]
    rest = fl[4 * CHUNK:]
    for k in range(0, len(rest), SMALL):
        groups["%s#s%d" % (g, k // SMALL)] = rest[k:k + SMALL]
order = sorted(groups, key=lambda g: (g.startswith("vdo/rns/speech"), g))
finished = set()
if os.path.exists(PROG):
    finished = {l.split("\t")[1] for l in open(PROG, encoding="utf-8") if l.startswith("done\t")}
total = len(order)
for k, g in enumerate(order, 1):
    if g in finished:
        continue
    fl = groups[g]
    shutil.rmtree(TMP, ignore_errors=True)
    for f in fl:
        dst = os.path.join(TMP, f); os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(os.path.join(CLS, f), dst)
    t = time.time()
    big = g.startswith("vdo/rns/speech")
    r = subprocess.run(["java", "-Xmx%s" % ("2g" if big else "2g"), "-jar", JAR, "--thread-count=%d" % (1 if big else 2),
                        "--log-level=warn", TMP, SRC], capture_output=True, text=True, encoding="utf-8", errors="replace")
    fails = r.stdout.count("couldn't be decompiled") + r.stderr.count("couldn't be decompiled")
    oom = (r.stdout + r.stderr).count("OutOfMemoryError")
    with open(PROG, "a", encoding="utf-8") as p:
        p.write("done\t%s\t%d classes\t%.0f s\texit %d\t%d methods failed\t%d OOM\t(batch %d/%d)\n"
                % (g, len(fl), time.time() - t, r.returncode, fails, oom, k, total))
    with open(os.path.join(S, "vineflower_batches.log"), "a", encoding="utf-8") as lg:
        lg.write("==== %s\n%s\n%s\n" % (g, r.stdout[-20000:], r.stderr[-20000:]))
shutil.rmtree(TMP, ignore_errors=True)
with open(PROG, "a", encoding="utf-8") as p:
    p.write("ALL BATCHES DONE\n")
