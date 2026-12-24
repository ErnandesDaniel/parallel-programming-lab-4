# Лабораторная работа №4 — «Высокопроизводительные вычисления»

Распараллеливание алгоритмов с использованием стандарта POSIX Threads.

Та же задача и вариант, что в ЛР №1–3; за основу взят код ЛР №3 (`lab3.c`,
OpenMP) и переписан на pthreads.

## Вариант

`A = 768`, `A mod 47 = 16`; `V = 1 + ((A mod 47) mod B)`.
Map M1 = `|tanh(x) − 1|` (V=3), Map M2 = `|sin(M2[i]+M2[i-1])|` (V=1),
Merge = `min(M1, M2)` (V=5), Sort = сортировка вставками (V=5),
Reduce = сумма `sin` по чётным `(int)(M2[i]/min)`. Диапазоны Generate:
`M1` — `[0.01, 3]`, `M2` — `[A, 10·A] = [768, 7680]`. Поправки против
вырождения (диапазон M1 и модуль в Map M1) — см. README ЛР1.

## Что сделано (pthreads вместо OpenMP)

- **Пул рабочих потоков** (`MAX_THREADS`), создаётся один раз за запуск;
  мастер ставит задания (функция-диапазон `range_fn`), потоки синхронизируются
  атомарными счётчиками (`generation`/`finished`, спин на `pause`).
- **Расписания:** `static` (по умолчанию, непрерывные блоки), `dynamic` и
  `guided` — свои реализации (атомарные `fetch_add`/CAS над общим счётчиком).
  К заданию сортировки половин (2 задачи) расписание не применяется — порция 1.
- **Привязка к ядрам:** `pthread_setaffinity_np`, потоки 0..T−1 → чётные CPU
  (0,2,4,… — по одному на физическое ядро), включается `LAB4_AFFINITY=1`.
- **Поток-индикатор прогресса** — отдельный pthread; общая переменная `g_done`
  под мьютексом `g_prog_mu`, ожидание — на условной переменной с монотонными
  часами (`pthread_cond_timedwait`); раз в секунду печатает `Прогресс: N%`.
- **Время** — `clock_gettime(CLOCK_MONOTONIC)`.
- Generate — тот же поток `rand_r`, что в ЛР1, блоками через `rand_advance`
  (skip-ahead), сортировка половин + слияние; **X совпадает с lab3 и lab1**
  (проверяется в `verify`).
- В `stderr` печатаются настройки и время по этапам: `stage_ms: Generate=…
  Map=… Merge=… Sort=… Reduce=…`.

## Сборка и запуск

```sh
make                                   # gcc -O3 -Wall -Werror -pthread -o lab4 lab4.c -lm

LAB4_THREADS=6 ./lab4 N                # 100 экспериментов (на больших N печатает «Прогресс: …%»)
./lab4 N verify                        # 5 экспериментов, печать X (как в lab3 и lab1)

LAB4_THREADS=6 LAB4_SCHED=guided LAB4_CHUNK=16 ./lab4 N
LAB4_THREADS=6 LAB4_SCHED=dynamic LAB4_CHUNK=64 ./lab4 N
LAB4_THREADS=6 LAB4_AFFINITY=1 ./lab4 N
```

Переменные окружения: `LAB4_THREADS` (по умолчанию — число логических CPU),
`LAB4_SCHED` (`static` | `dynamic` | `guided`), `LAB4_CHUNK`, `LAB4_AFFINITY`.

## Эксперименты

Скрипт `scripts/lab4.py` использует бинарники ЛР3 из соседнего проекта
`../parallel-programming-lab-3` (`lab3`, `lab3_prof`, `lab3_noomp` — собрать
`make` и `make lab3_prof` там).

```sh
python3 scripts/lab4.py series   --threads 6 --repeats 3 --out results/series_compare.csv
python3 scripts/lab4.py profile  --threads 6 --repeats 3 --out results/profile_stages.csv
python3 scripts/lab4.py variants --threads 6 --out results/variants.csv
~/.venvs/lab1/bin/python scripts/lab4.py plot
```

## Структура проекта

```
lab4.c              — программа (POSIX Threads)
Makefile            — сборка
scripts/lab4.py     — сравнение с OpenMP, профиль этапов, варианты, графики
results/            — series_compare.csv, profile_stages.csv, variants.csv,
                      lab3_series_N.csv (данные ЛР3), графики PNG
docs/report.md      — черновик отчёта
docs/demo.md        — сценарий демонстрации
```

## Отчёт

Сравнение OpenMP и pthreads, доли этапов, варианты расписаний/привязки,
оценка трудозатрат и выводы — в `docs/report.md`.
