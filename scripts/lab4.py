#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Эксперименты ЛР №4 (POSIX Threads) и сравнение с OpenMP (ЛР3).

Подкоманды:
  series    — время pthread-версии по N и сравнение с OpenMP (lab3) и seq
  profile   — время по этапам для OpenMP (lab3_prof) и pthreads (lab4)
  variants  — варианты pthread-версии: расписания dynamic/guided, привязка, 1 поток
  plot      — графики по CSV

Запуск из корня проекта (бинарники lab3/lab3_prof лежат в ../parallel-programming-lab-3):
  python3 scripts/lab4.py series   --threads 6 --repeats 3 --out results/series_compare.csv
  python3 scripts/lab4.py profile  --threads 6 --repeats 3 --out results/profile_stages.csv
  python3 scripts/lab4.py variants --threads 6 --out results/variants.csv
  ~/.venvs/lab1/bin/python scripts/lab4.py plot
"""

import argparse
import csv
import os
import re
import statistics
import subprocess
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PARENT = os.path.dirname(ROOT)
LAB4 = os.path.join(ROOT, "lab4")
LAB3_DIR = os.path.join(PARENT, "parallel-programming-lab-3")
LAB3 = os.path.join(LAB3_DIR, "lab3")
LAB3_PROF = os.path.join(LAB3_DIR, "lab3_prof")
LAB3_NOOMP = os.path.join(LAB3_DIR, "lab3_noomp")
RES = os.path.join(ROOT, "results")

MS_RE = re.compile(r"Milliseconds passed:\s*(-?[0-9.]+)")
STAGE_RE = re.compile(
    r"stage_ms:\s*Generate=([0-9.]+)\s+Map=([0-9.]+)\s+Merge=([0-9.]+)\s+"
    r"Sort=([0-9.]+)\s+Reduce=([0-9.]+)")
STAGES = ["Generate", "Map", "Merge", "Sort", "Reduce"]

POINTS = [250, 500, 1000, 2000, 4000, 8000, 12000, 18000, 96200, 174400,
          252600, 330800, 409000, 487200, 565400, 643600, 721800, 800000]


def write_csv(path, header, rows):
    d = os.path.dirname(path)
    if d:
        os.makedirs(d, exist_ok=True)
    with open(path, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(header)
        w.writerows(rows)


def read_csv(path):
    with open(path, encoding="utf-8") as f:
        return list(csv.DictReader(f))


def run_once(binary, n, env_extra=None):
    """Один запуск -> (мс, ok, этапы или None)."""
    env = os.environ.copy()
    for k in ("OMP_NUM_THREADS", "LAB4_THREADS", "LAB4_SCHED", "LAB4_CHUNK",
              "LAB4_AFFINITY"):
        env.pop(k, None)
    if env_extra:
        env.update(env_extra)

    t0 = time.monotonic()
    p = subprocess.run([binary, str(n)], capture_output=True, text=True, env=env)
    wall = (time.monotonic() - t0) * 1000.0
    if p.returncode != 0:
        raise SystemExit("%s %d: код %d\n%s%s"
                         % (binary, n, p.returncode, p.stdout, p.stderr))
    m = MS_RE.search(p.stdout)
    if not m:
        raise SystemExit("не разобран вывод:\n%s" % p.stdout)
    ms = float(m.group(1))

    stages = None
    sm = STAGE_RE.search(p.stderr)
    if sm:
        stages = tuple(float(x) for x in sm.groups())

    ok = ms > 0 and -15.0 <= wall - ms <= 80.0
    return ms, ok, stages


def valid_once(binary, n, env_extra=None, label=""):
    while True:
        ms, ok, stages = run_once(binary, n, env_extra)
        if ok:
            return ms, stages
        print("  ! %s: насчитано %.3f мс — выброс/скачок часов, перезамер"
              % (label or ("N=%d" % n), ms), flush=True)


# --------------------------------------------------------------------------

def cmd_series(a):
    baseline_path = os.path.join(RES, "lab3_series_N.csv")
    base = {}
    for r in read_csv(baseline_path):
        base[int(r["N"])] = (float(r["seq_ms"]), float(r["par_ms"]),
                             float(r["speedup"]))
    ns = POINTS
    env = {"LAB4_THREADS": str(a.threads)}
    print("Серия pthreads (static, threads=%d), повторов %d, точек %d"
          % (a.threads, a.repeats, len(ns)), flush=True)

    valid_once(LAB4, ns[-1], env, "прогрев")
    vals = {n: [] for n in ns}
    for r in range(a.repeats):
        order = ns if r % 2 == 0 else list(reversed(ns))
        print("Раунд %d/%d (%s):" % (r + 1, a.repeats,
                                     "прямой" if r % 2 == 0 else "обратный"), flush=True)
        for n in order:
            ms, _ = valid_once(LAB4, n, env, "N=%d" % n)
            vals[n].append(ms)
            print("  N=%-8d %9.3f мс" % (n, ms), flush=True)

    rows = []
    print("\n%-8s %9s %9s %9s %8s %8s" % ("N", "seq", "OpenMP", "pthreads",
                                          "S_omp", "S_pth"))
    for n in ns:
        seq_ms, omp_ms, sp_omp = base[n]
        pth = statistics.median(vals[n])
        sp_pth = seq_ms / pth
        rows.append([n, seq_ms, omp_ms] + [round(v, 3) for v in vals[n]]
                    + [round(pth, 3), round(sp_omp, 3), round(sp_pth, 3)])
        print("%-8d %9.3f %9.3f %9.3f %8.3f %8.3f"
              % (n, seq_ms, omp_ms, pth, sp_omp, sp_pth))

    header = (["N", "seq_ms", "omp_ms"] + ["pth%d" % (i + 1) for i in range(a.repeats)]
              + ["pth_ms", "speedup_omp", "speedup_pth"])
    write_csv(a.out, header, rows)
    print("записано: %s" % a.out)


# --------------------------------------------------------------------------

def cmd_profile(a):
    progs = [("OpenMP", LAB3_PROF, {"OMP_NUM_THREADS": str(a.threads)}),
             ("pthreads", LAB4, {"LAB4_THREADS": str(a.threads)})]
    ns = POINTS
    rows = []
    for name, binary, env in progs:
        print("Профилирование этапов: %s, повторов %d" % (name, a.repeats), flush=True)
        for n in ns:
            acc = [[] for _ in STAGES]
            for _ in range(a.repeats):
                _, stages = valid_once(binary, n, env, "%s N=%d" % (name, n))
                if stages is None:
                    raise SystemExit("нет stage_ms в stderr от %s" % binary)
                for i, v in enumerate(stages):
                    acc[i].append(v)
            med = [statistics.median(acc[i]) for i in range(len(STAGES))]
            rows.append([name, n] + [round(v, 3) for v in med])
            print("  %-8s N=%-8d %s" % (name, n,
                                        " ".join("%s=%.2f" % (s, v)
                                                 for s, v in zip(STAGES, med))),
                  flush=True)

    header = ["prog", "N"] + STAGES
    write_csv(a.out, header, rows)
    print("записано: %s" % a.out)


# --------------------------------------------------------------------------

def cmd_variants(a):
    t = str(a.threads)
    all_cfg = [
        ("static", {"LAB4_THREADS": t}),
        ("static + affinity", {"LAB4_THREADS": t, "LAB4_AFFINITY": "1"}),
        ("dynamic, chunk=1", {"LAB4_THREADS": t, "LAB4_SCHED": "dynamic", "LAB4_CHUNK": "1"}),
        ("dynamic, chunk=16", {"LAB4_THREADS": t, "LAB4_SCHED": "dynamic", "LAB4_CHUNK": "16"}),
        ("dynamic, chunk=64", {"LAB4_THREADS": t, "LAB4_SCHED": "dynamic", "LAB4_CHUNK": "64"}),
        ("guided, chunk=1", {"LAB4_THREADS": t, "LAB4_SCHED": "guided", "LAB4_CHUNK": "1"}),
        ("guided, chunk=16", {"LAB4_THREADS": t, "LAB4_SCHED": "guided", "LAB4_CHUNK": "16"}),
        ("1 поток", {"LAB4_THREADS": "1"}),
    ]
    big = {"static", "static + affinity", "dynamic, chunk=64", "guided, chunk=16",
           "1 поток"}

    plan = [(18000, all_cfg, 5), (800000, [c for c in all_cfg if c[0] in big], 3)]
    rows = []
    for n, cfgs, repeats in plan:
        print("Варианты pthreads, N=%d, повторов %d:" % (n, repeats), flush=True)
        vals = [[] for _ in cfgs]
        for r in range(repeats):
            order = range(len(cfgs)) if r % 2 == 0 else range(len(cfgs) - 1, -1, -1)
            for i in order:
                name, env = cfgs[i]
                ms, _ = valid_once(LAB4, n, env, "%s N=%d" % (name, n))
                vals[i].append(ms)
        print("%-22s %10s %10s  %s" % ("вариант", "медиана", "разброс", "запуски"))
        for i, (name, env) in enumerate(cfgs):
            med = statistics.median(vals[i])
            spread = "%g..%g" % (min(vals[i]), max(vals[i]))
            rows.append([n, name] + [round(v, 3) for v in vals[i]] + [round(med, 3)])
            print("%-22s %10.2f %10s  %s"
                  % (name, med, spread, ", ".join("%.1f" % v for v in vals[i])),
                  flush=True)

    header = ["N", "variant", "runs", "median_ms"]
    out_rows = []
    for row in rows:
        n, name = row[0], row[1]
        runs = row[2:-1]
        med = row[-1]
        out_rows.append([n, name, ";".join("%g" % v for v in runs), med])
    write_csv(a.out, header, out_rows)
    print("записано: %s" % a.out)


# --------------------------------------------------------------------------

def _mpl():
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    return plt


def cmd_plot(a):
    plt = _mpl()
    res = a.dir
    made = []

    # --- сравнение времени и ускорения OpenMP vs pthreads ---
    path = os.path.join(res, "series_compare.csv")
    if os.path.exists(path):
        rows = read_csv(path)
        ns = [int(r["N"]) for r in rows]
        seq = [float(r["seq_ms"]) for r in rows]
        omp = [float(r["omp_ms"]) for r in rows]
        pth = [float(r["pth_ms"]) for r in rows]
        s_omp = [float(r["speedup_omp"]) for r in rows]
        s_pth = [float(r["speedup_pth"]) for r in rows]

        fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(13, 5), dpi=150)
        ax1.plot(ns, seq, marker="o", color="#1f77b4", label="seq (lab3_noomp)")
        ax1.plot(ns, omp, marker="s", color="#2ca02c", label="OpenMP (lab3)")
        ax1.plot(ns, pth, marker="^", color="#d62728", linestyle="--",
                 label="POSIX Threads (lab4)")
        ax1.set_xscale("log")
        ax1.set_xlabel("N (лог. шкала)")
        ax1.set_ylabel("время, мс")
        ax1.set_title("Время: последовательная, OpenMP и pthreads")
        ax1.grid(alpha=0.3, which="both")
        ax1.legend()

        ax2.plot(ns, s_omp, marker="s", color="#2ca02c", label="OpenMP (6 потоков)")
        ax2.plot(ns, s_pth, marker="^", color="#d62728", linestyle="--",
                 label="POSIX Threads (6 потоков)")
        ax2.axhline(1.0, color="#999999", linestyle=":", linewidth=1)
        ax2.set_xscale("log")
        ax2.set_xlabel("N (лог. шкала)")
        ax2.set_ylabel("ускорение S = T_seq / T_par")
        ax2.set_title("Ускорение: OpenMP против pthreads")
        ax2.grid(alpha=0.3, which="both")
        ax2.legend()
        fig.tight_layout()
        out = os.path.join(res, "compare_omp_pthreads.png")
        fig.savefig(out)
        plt.close(fig)
        made.append(out)

    # --- нормированная диаграмма с областями и накоплением по этапам ---
    path = os.path.join(res, "profile_stages.csv")
    if os.path.exists(path):
        rows = read_csv(path)
        progs = ["OpenMP", "pthreads"]
        fig, axes = plt.subplots(1, 2, figsize=(13, 5), dpi=150, sharey=True)
        colors = ["#1f77b4", "#ff7f0e", "#2ca02c", "#d62728", "#9467bd"]
        for ax, prog in zip(axes, progs):
            sub = [r for r in rows if r["prog"] == prog]
            ns = [int(r["N"]) for r in sub]
            pos = list(range(len(ns)))
            shares = []
            for st in STAGES:
                tot = [sum(float(r[s]) for s in STAGES) for r in sub]
                shares.append([float(r[st]) / t if t > 0 else 0.0
                               for r, t in zip(sub, tot)])
            ax.stackplot(pos, *shares, labels=STAGES, colors=colors)
            step = 3
            ax.set_xticks(pos[::step])
            ax.set_xticklabels([str(n) for n in ns[::step]], rotation=45,
                               fontsize=8)
            ax.set_ylim(0, 1)
            ax.set_xlim(0, len(ns) - 1)
            ax.set_xlabel("N")
            ax.set_title("%s, 6 потоков: доли времени этапов" % prog)
            ax.grid(alpha=0.2)
        axes[0].set_ylabel("доля времени этапа (0..1)")
        handles, labels = axes[0].get_legend_handles_labels()
        fig.legend(handles, labels, loc="lower center", ncol=5, fontsize=9)
        fig.tight_layout(rect=[0, 0.06, 1, 1])
        out = os.path.join(res, "stage_shares.png")
        fig.savefig(out)
        plt.close(fig)
        made.append(out)

    # --- варианты pthreads ---
    path = os.path.join(res, "variants.csv")
    if os.path.exists(path):
        rows = read_csv(path)
        ns = sorted({int(r["N"]) for r in rows})
        fig, axes = plt.subplots(1, len(ns), figsize=(6 * len(ns), 4.8), dpi=150)
        if len(ns) == 1:
            axes = [axes]
        for ax, n in zip(axes, ns):
            sub = [r for r in rows if int(r["N"]) == n]
            names = [r["variant"] for r in sub]
            vals = [float(r["median_ms"]) for r in sub]
            y = range(len(sub))
            ax.barh(list(y), vals, color="#3b7dd8")
            ax.set_yticks(list(y))
            ax.set_yticklabels(names, fontsize=8)
            ax.invert_yaxis()
            for i, v in enumerate(vals):
                ax.annotate("%.1f" % v, (v, i), xytext=(3, 0),
                            textcoords="offset points", va="center", fontsize=8)
            ax.set_xlabel("время, мс")
            ax.set_title("pthreads: варианты при N = %d" % n)
            ax.set_xlim(0, max(vals) * 1.25)
            ax.grid(alpha=0.3, axis="x")
        fig.tight_layout()
        out = os.path.join(res, "variants.png")
        fig.savefig(out)
        plt.close(fig)
        made.append(out)

    for o in made:
        print("записано: %s" % o)


def main():
    p = argparse.ArgumentParser(description="Эксперименты ЛР №4 (POSIX Threads)")
    sub = p.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("series", help="серия по N и сравнение с OpenMP")
    s.add_argument("--threads", type=int, default=6)
    s.add_argument("--repeats", type=int, default=3)
    s.add_argument("--out", default=os.path.join(RES, "series_compare.csv"))
    s.set_defaults(func=cmd_series)

    pf = sub.add_parser("profile", help="время по этапам OpenMP и pthreads")
    pf.add_argument("--threads", type=int, default=6)
    pf.add_argument("--repeats", type=int, default=3)
    pf.add_argument("--out", default=os.path.join(RES, "profile_stages.csv"))
    pf.set_defaults(func=cmd_profile)

    v = sub.add_parser("variants", help="варианты pthreads (расписания, affinity, 1 поток)")
    v.add_argument("--threads", type=int, default=6)
    v.add_argument("--out", default=os.path.join(RES, "variants.csv"))
    v.set_defaults(func=cmd_variants)

    pl = sub.add_parser("plot", help="графики")
    pl.add_argument("--dir", default=RES)
    pl.set_defaults(func=cmd_plot)

    a = p.parse_args()
    a.func(a)


if __name__ == "__main__":
    main()
