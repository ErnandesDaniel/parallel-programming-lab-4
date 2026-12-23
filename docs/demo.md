# Демонстрация и защита ЛР №4 — сценарий

Лабораторная работа №4: распараллеливание алгоритмов стандартом POSIX Threads.
Задача и вариант те же, что в ЛР1–3; `lab4.c` — переписанный на pthreads
`lab3.c` (OpenMP) с тем же алгоритмом.

## 1. Файлы

| Файл | Что это |
|---|---|
| `lab4.c` | pthread-версия: пул потоков, расписания static/dynamic/guided, привязка к ядрам, поток прогресса под мьютексом, время `clock_gettime(CLOCK_MONOTONIC)`, Generate через `rand_advance` |
| `Makefile` | `gcc -O3 -Wall -Werror -pthread -o lab4 lab4.c -lm` |
| `scripts/lab4.py` | Сравнение с OpenMP по N, профиль этапов, варианты, графики |
| `results/series_compare.csv`, `profile_stages.csv`, `variants.csv` | Замеры (+ `lab3_series_N.csv` — данные ЛР3) |
| `results/compare_omp_pthreads.png`, `stage_shares.png`, `variants.png` | Графики |
| `docs/report.md` | Черновик отчёта |

## 2. Живая демонстрация

```sh
cd parallel-programming-lab-4
make

LAB4_THREADS=6 ./lab4 18000               # ~48 мс (OpenMP ~47 мс, seq ~110 мс)
LAB4_THREADS=6 ./lab4 800000              # ~2.9 с; печатает «Прогресс: ..%» и stage_ms
./lab4 18000 verify                       # X: -54.999959876, -40.237577942, … — как в lab3 и lab1
LAB4_THREADS=6 LAB4_SCHED=dynamic LAB4_CHUNK=1 ./lab4 18000   # ~200 мс — плохо (атомик на порцию)
LAB4_THREADS=6 LAB4_SCHED=guided LAB4_CHUNK=16 ./lab4 18000   # ~50 мс
LAB4_THREADS=6 LAB4_AFFINITY=1 ./lab4 800000
```

`stderr` печатает настройки (`pthreads: threads=6, sched=static, chunk=1, affinity=0`)
и время по этапам (`stage_ms: Generate=… Map=… Merge=… Sort=… Reduce=…`).

## 3. Как устроено (что рассказывать)

- **Пул потоков**: `MAX_THREADS` рабочих потоков создаются один раз; мастер
  (`pool_run`) задаёт функцию-диапазон `range_fn(lo, hi, tid, ctx)` и длину `n`,
  увеличивает атомарный `generation`; потоки крутятся в коротком спине
  (`__builtin_ia32_pause`) на `generation`, выполняют порцию и делают
  `fetch_add` в `finished`; мастер ждёт `finished == T`.
- **Задания** (по этапам): `job_gen_m1`, `job_gen_m2` (skip-ahead: `rand_advance`
  от `lo`, внутри блока обычный `rand_r` — как в ЛР1), `job_map_m1`,
  `job_copy_m2`, `job_map_m2`, `job_merge`, `job_sort` (диапазон `[0,2)` — две
  половины), `job_min`/`job_sum` (частичные результаты в `partial[tid]`, потом
  свёртка в мастере).
- **Расписания**: static — блочное `[n*tid/T, n*(tid+1)/T)`; dynamic —
  `fetch_add(chunk)` на общий счётчик `next`; guided — порция ≈ остаток/(2·T),
  не меньше chunk, через CAS. Для задания сортировки порция всегда 1 (аналог
  OpenMP `sections`).
- **Привязка**: `pthread_setaffinity_np`, потоки 0..T−1 → CPU 0,2,4,… (по
  одному на физическое ядро) при `LAB4_AFFINITY=1`.
- **Поток прогресса**: отдельный pthread; `g_done`/`g_total` под мьютексом
  `g_prog_mu`; ожидание — `pthread_cond_timedwait` с монотонными часами; при
  `g_done == g_total` — выход; раз в секунду `printf("Прогресс: %d%%")`.
- **Время** — `clock_gettime(CLOCK_MONOTONIC)`; X совпадает с lab3 и lab1.

## 4. Что показывают графики

**`compare_omp_pthreads.png`**:
- время: seq, OpenMP, pthreads при 6 потоках по N (лог. шкала);
- ускорение: OpenMP ~2.22–2.33, pthreads ~2.21–2.30 на больших N — различия
  в пределах разброса (на 800 000: 2949.5 против 2887.9 мс, S 2.240 против
  2.288; на 18 000: 47.44 против 48.42 мс);
- на малых N обе версии близки (250: 1.29 против 1.51 мс; 500–1000 — на уровне).

**`stage_shares.png`** — нормированная диаграмма с областями и накоплением
(доли этапов по N, отдельно OpenMP и pthreads):
- на больших N: Sort ≈ 80 %, Reduce ≈ 9.2 %, Map ≈ 6.5 %, Generate ≈ 4 %,
  Merge ≈ 0.4 % — у обеих программ доли практически совпадают;
- Sort параллелится только на 2 половины → предел ускорения ~2.2–2.3.

**`variants.png`** — варианты pthreads при N = 18 000 и 800 000:
- N=18 000: static 48.7; static+affinity 56.5; dynamic,1 200.6; dynamic,16
  57.4; dynamic,64 50.6; guided,1 51.8; guided,16 49.6; 1 поток 106.2 мс;
- N=800 000: static 3142.5; static+affinity 3006.9; dynamic,64 3299.7;
  guided,16 2973.4; 1 поток 6226.5 мс (разброс между сериями до ±10 %).

## 5. Главные находки для защиты

1. **Sync пула решает всё**: на mutex/condvar pthread-пул давал 147 мс при
   N=18 000 (3× хуже OpenMP); после перехода на атомарный спин с `pause` —
   ~48 мс, как у OpenMP.
2. **dynamic chunk=1** в нашей реализации — атомик на каждую порцию →
   200.6 мс на N=18 000 (в 4 раза медленнее static); guided с chunk=1 и
   dynamic/guided с chunk ≥ 64 — в пределах 50–57 мс.
3. **Баг с сортировкой**: если применять chunk≥16 к заданию из 2 половин, один
   поток забирает обе → сортировка сериализуется (N=800 000 ~5000 мс вместо
   ~2900). Исправлено: для задания сортировки порция всегда 1.
4. **Affinity** (pthread_setaffinity_np на чётные CPU) — эффект в пределах
   разброса (±4–15 %): на WSL2 vCPU всё равно планирует гипервизор Windows.
5. **Трудозатраты**: `lab1.c` 233 строки → `lab3.c` 533 (+300) → `lab4.c` 860
   (+327 к ЛР3, +627 к ЛР1). Оценка времени: OpenMP ~1–1.5 ч, pthreads
   ~3–4 ч (в 2–3 раза больше).
6. **1 поток** у pthread-версии даёт ~seq (106.2 против 110.5 мс на N=18 000);
   X совпадает с OpenMP и ЛР1 (`-54.999959876, -40.237577942, …`; сумма
   100 экспериментов 1562.332374870).
