# Демонстрация и защита ЛР №4 — сценарий

Лабораторная работа №4: распараллеливание алгоритмов стандартом POSIX Threads.
Задача и вариант те же, что в ЛР1–3; `lab4.c` — переписанный на pthreads
`lab3.c` (OpenMP) с тем же алгоритмом.

## 1. Файлы

| Файл | Что это |
|---|---|
| `lab4.c` | pthread-версия: пул потоков, расписания static/dynamic/guided, привязка к ядрам, поток прогресса под мьютексом, время `clock_gettime(CLOCK_MONOTONIC)` |
| `Makefile` | `gcc -O3 -Wall -Werror -pthread -o lab4 lab4.c -lm` |
| `scripts/lab4.py` | Сравнение с OpenMP по N, профиль этапов, варианты, графики |
| `results/series_compare.csv`, `profile_stages.csv`, `variants.csv` | Замеры (+ `lab3_series_N.csv` — данные ЛР3) |
| `results/compare_omp_pthreads.png`, `stage_shares.png`, `variants.png` | Графики |
| `docs/report.md` | Черновик отчёта |

## 2. Живая демонстрация

```sh
cd parallel-programming-lab-4
make

LAB4_THREADS=6 ./lab4 18000               # ~46–51 мс (OpenMP ~46 мс, seq ~104 мс)
LAB4_THREADS=6 ./lab4 800000              # ~2.7–2.8 с; печатает «Прогресс: ..%» и stage_ms
./lab4 18000 verify                       # X: 23.214170853, 9.942620738, … — как в lab3
LAB4_THREADS=6 LAB4_SCHED=dynamic LAB4_CHUNK=1 ./lab4 18000   # ~200 мс — плохо (атомик на порцию)
LAB4_THREADS=6 LAB4_SCHED=guided LAB4_CHUNK=16 ./lab4 18000   # ~47 мс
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
- **Задания** (по этапам): `job_gen_m1`, `job_gen_m2` (зёрна `element_seed`),
  `job_map_m1`, `job_copy_m2`, `job_map_m2`, `job_merge`, `job_sort` (диапазон
  `[0,2)` — две половины), `job_min`/`job_sum` (частичные результаты в
  `partial[tid]`, потом свёртка в мастере).
- **Расписания**: static — блочное `[n*tid/T, n*(tid+1)/T)`; dynamic —
  `fetch_add(chunk)` на общий счётчик `next`; guided — порция ≈ остаток/(2·T),
  не меньше chunk, через CAS. Для задания сортировки порция всегда 1 (аналог
  OpenMP `sections`).
- **Привязка**: `pthread_setaffinity_np`, потоки 0..T−1 → CPU 0,2,4,… (по
  одному на физическое ядро) при `LAB4_AFFINITY=1`.
- **Поток прогресса**: отдельный pthread; `g_done`/`g_total` под мьютексом
  `g_prog_mu`; ожидание — `pthread_cond_timedwait` с монотонными часами; при
  `g_done == g_total` — выход; раз в секунду `printf("Прогресс: %d%%")`.
- **Время** — `clock_gettime(CLOCK_MONOTONIC)`; X совпадает с `lab3` бит-в-бит.

## 4. Что показывают графики

**`compare_omp_pthreads.png`**:
- время: seq, OpenMP, pthreads при 6 потоках по N (лог. шкала);
- ускорение: OpenMP ~2.16–2.34, pthreads ~2.08–2.20 на больших N (OpenMP
  быстрее на ~5–10 %);
- на малых N OpenMP заметно быстрее (N=500: 1.74 против 2.66 мс, S 1.30 против
  0.85; N=1000: 2.81 против 3.27 мс) — дороже диспетчеризация заданий.

**`stage_shares.png`** — нормированная диаграмма с областями и накоплением
(доли этапов по N, отдельно OpenMP и pthreads):
- на больших N: Sort ≈ 80 %, Reduce ≈ 9 %, Map ≈ 6.5 %, Generate ≈ 4 %,
  Merge ≈ 0.4 % — у обеих программ доли практически совпадают;
- Sort параллелится только на 2 половины → предел ускорения ~2.2–2.3.

**`variants.png`** — варианты pthreads при N = 18 000 и 800 000:
- N=18 000: static 45.7; static+affinity 48.4; dynamic,1 203.5; dynamic,16
  55.5; dynamic,64 47.8; guided,1 49.3; guided,16 47.4; 1 поток 103.4 мс;
- N=800 000: static 3108; static+affinity 3036; dynamic,64 3130; guided,16
  2953; 1 поток 6380 мс (разброс между сериями до ±10 %).

## 5. Главные находки для защиты

1. **Sync пула решает всё**: на mutex/condvar pthread-пул давал 147 мс при
   N=18 000 (3× хуже OpenMP); после перехода на атомарный спин с `pause` —
   46–51 мс, как у OpenMP.
2. **dynamic chunk=1** в нашей реализации — атомик на каждую порцию →
   203 мс на N=18 000 (в 4.5 раза медленнее static); guided с chunk=1 и
   dynamic/guided с chunk ≥ 64 — в пределах 47–55 мс.
3. **Баг с сортировкой**: если применять chunk≥16 к заданию из 2 половин, один
   поток забирает обе → сортировка сериализуется (N=800 000 ~5000 мс вместо
   ~2800). Исправлено: для задания сортировки порция всегда 1.
4. **Affinity** (pthread_setaffinity_np на чётные CPU) — эффект в пределах
   разброса (±2–5 %): на WSL2 vCPU всё равно планирует гипервизор Windows.
5. **Трудозатраты**: `lab1.c` 233 строки → `lab3.c` 479 (+246) → `lab4.c` 827
   (+348 к ЛР3, +594 к ЛР1). Оценка времени: OpenMP ~1–1.5 ч, pthreads
   ~3–4 ч (в 2–3 раза больше).
6. **1 поток** у pthread-версии даёт ~seq (103.4 против 103.9 мс на N=18 000);
   X совпадает с OpenMP бит-в-бит.
