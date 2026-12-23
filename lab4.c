/*
 * Лабораторная работа №4. Высокопроизводительные вычисления.
 * Распараллеливание алгоритмов с использованием стандарта POSIX Threads.
 *
 * Та же задача и вариант, что в ЛР1-ЛР3; исходная программа -- лаб3 (OpenMP):
 *   Map M1  (табл. 1, B=7, V=5) : M1[i] = (M1[i] / pi)^3
 *   Map M2  (табл. 2, B=8, V=1) : M2[i] = |sin(M2[i] + M2[i-1])|
 *   Merge   (табл. 3, B=6, V=3) : M2[i] = M1[i] * M2[i]
 *   Sort    (табл. 4, B=6, V=3) : пирамидальная сортировка (HeapSort)
 *   Reduce                      : сумма sin(M2[i]) для элементов, у которых
 *                                 целая часть M2[i] / min(M2) чётна
 *
 * Отличие от lab3.c: вместо директив OpenMP -- стандарт POSIX Threads:
 *   - пул из рабочего числа потоков (создаются один раз за запуск);
 *   - расписания: static (по умолчанию), dynamic и guided (свои реализации);
 *   - привязка потоков к ядрам (pthread_setaffinity_np), включается
 *     переменной окружения LAB4_AFFINITY=1;
 *   - поток-индикатор прогресса -- отдельный pthread; общая переменная
 *     g_done защищена мьютексом (и условной переменной);
 *   - время -- clock_gettime(CLOCK_MONOTONIC) (монотонные часы);
 *   - те же Generate (тот же поток rand_r, что в ЛР1, блоками через
 *     rand_advance -- не зависит от числа потоков), сортировка половин + слияние,
 *     X совпадает с lab3.
 *
 * Настройки (переменные окружения):
 *   LAB4_THREADS  -- число рабочих потоков (по умолчанию -- число логических CPU)
 *   LAB4_SCHED    -- static (по умолчанию) | dynamic | guided
 *   LAB4_CHUNK    -- размер порции для dynamic; минимальная порция для guided
 *                    (по умолчанию 1)
 *   LAB4_AFFINITY -- 1: привязать рабочие потоки к ядрам (по одному на
 *                    физическое ядро: CPU 0,2,4,...), иначе не привязывать
 *
 * Сборка: gcc -O3 -Wall -Werror -pthread -o lab4 lab4.c -lm
 * Запуск: ./lab4 N          -- 100 экспериментов
 *         ./lab4 N verify   -- 5 экспериментов, печатает X на каждой итерации
 * В stderr печатаются настройки и (по завершении) время по этапам.
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <time.h>
#include <sched.h>
#include <pthread.h>

#define PI 3.14159265358979323846

/* A = Ф*И*О. Используется как граница диапазона на этапе Generate. */
#define GEN_A 784.0

#ifndef EXPERIMENTS
#define EXPERIMENTS 100
#endif
#define VERIFY_EXPERIMENTS 5

#define MAX_THREADS 64

/* ------------------------------------------------------------------ */
/*  Конфигурация                                                       */
/* ------------------------------------------------------------------ */

enum { SCHED_STATIC = 0, SCHED_DYNAMIC = 1, SCHED_GUIDED = 2 };

static int g_threads = 1;      /* число рабочих потоков */
static int g_sched = SCHED_STATIC;
static int g_chunk = 1;        /* порция dynamic / минимальная порция guided */
static int g_affinity = 0;     /* привязка потоков к ядрам */

static const char *sched_name(int s)
{
    if (s == SCHED_DYNAMIC) return "dynamic";
    if (s == SCHED_GUIDED) return "guided";
    return "static";
}

/* Монотонное время в секундах. */
static double now_sec(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ------------------------------------------------------------------ */
/*  Пул рабочих потоков и расписания                                   */
/* ------------------------------------------------------------------ */

/* Функция-задание: обработать диапазон [lo, hi) в потоке tid. */
typedef void (*range_fn)(int lo, int hi, int tid, void *ctx);

/* Задание сортировки половин (определено ниже) — ему расписание не применяется */
static void job_sort(int lo, int hi, int tid, void *ctx);

typedef struct {
    pthread_t threads[MAX_THREADS];
    int tids[MAX_THREADS];
    int nthreads;
    volatile int generation;   /* номер задания (увеличивает мастер) */
    volatile int finished;     /* сколько потоков завершили задание */
    volatile int shutdown;
    range_fn fn;
    void *ctx;
    int n;
    volatile int next;         /* следующий индекс для dynamic/guided */
} pool_t;

static pool_t g_pool;

/* Привязка рабочего потока tid к ядру: при ncpu >= 12 -- по одному потоку на
 * физическое ядро (чётные CPU 0,2,4,...), иначе по кругу. */
static void pin_worker(int tid)
{
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    cpu_set_t set;
    int cpu;

    if (ncpu <= 0) {
        return;
    }
    if (ncpu >= 12) {
        cpu = (2 * tid) % (int)ncpu;
    } else {
        cpu = tid % (int)ncpu;
    }
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}

/* Рабочий поток: ждёт новое задание (короткий спин), выполняет свою часть
 * по выбранному расписанию, отмечает завершение атомарным счётчиком. */
static void *worker_main(void *arg)
{
    int tid = *(int *)arg;
    int my_gen = 0;

    if (g_affinity) {
        pin_worker(tid);
    }

    for (;;) {
        int gen;
        range_fn fn;
        void *ctx;
        int n, nt, sched, chunk;

        while ((gen = __atomic_load_n(&g_pool.generation, __ATOMIC_ACQUIRE))
               == my_gen) {
            __builtin_ia32_pause();
        }
        my_gen = gen;
        if (__atomic_load_n(&g_pool.shutdown, __ATOMIC_ACQUIRE)) {
            break;
        }
        fn = g_pool.fn;
        ctx = g_pool.ctx;
        n = g_pool.n;
        nt = g_pool.nthreads;
        sched = g_sched;
        chunk = g_chunk;
        if (fn == job_sort) {
            /* сортировка половин — 2 независимые задачи (аналог sections):
             * расписание dynamic/guided к ней не применяется */
            chunk = 1;
        }

        if (sched == SCHED_STATIC) {
            /* static: каждому потоку -- свой непрерывный блок */
            int lo = (int)((long long)n * tid / nt);
            int hi = (int)((long long)n * (tid + 1) / nt);

            if (lo < hi) {
                fn(lo, hi, tid, ctx);
            }
        } else if (sched == SCHED_DYNAMIC) {
            /* dynamic: поток берёт следующую порцию chunk атомарным ++ */
            for (;;) {
                int lo = __atomic_fetch_add(&g_pool.next, chunk, __ATOMIC_RELAXED);
                int hi = lo + chunk;

                if (lo >= n) {
                    break;
                }
                if (hi > n) {
                    hi = n;
                }
                fn(lo, hi, tid, ctx);
            }
        } else {
            /* guided: порция ~ остаток / (2 * nt), не меньше chunk (CAS) */
            for (;;) {
                int cur = __atomic_load_n(&g_pool.next, __ATOMIC_RELAXED);
                int rem, sz, hi;

                if (cur >= n) {
                    break;
                }
                rem = n - cur;
                sz = rem / (2 * nt);
                if (sz < chunk) {
                    sz = chunk;
                }
                hi = cur + sz;
                if (hi > n) {
                    hi = n;
                }
                if (__atomic_compare_exchange_n(&g_pool.next, &cur, hi, 0,
                                                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                    fn(cur, hi, tid, ctx);
                }
            }
        }

        __atomic_fetch_add(&g_pool.finished, 1, __ATOMIC_RELEASE);
    }
    return NULL;
}

static int pool_init(int nthreads)
{
    int i;

    if (nthreads < 1) {
        nthreads = 1;
    }
    if (nthreads > MAX_THREADS) {
        nthreads = MAX_THREADS;
    }
    g_pool.nthreads = nthreads;
    g_pool.generation = 0;
    g_pool.finished = 0;
    g_pool.shutdown = 0;
    g_pool.fn = NULL;
    g_pool.ctx = NULL;
    g_pool.n = 0;
    g_pool.next = 0;

    if (nthreads <= 1) {
        return 0;
    }
    for (i = 0; i < nthreads; i++) {
        g_pool.tids[i] = i;
        if (pthread_create(&g_pool.threads[i], NULL, worker_main, &g_pool.tids[i]) != 0) {
            return -1;
        }
    }
    return 0;
}

static void pool_destroy(void)
{
    int i;

    if (g_pool.nthreads > 1) {
        __atomic_store_n(&g_pool.shutdown, 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_pool.generation, 1, __ATOMIC_RELEASE);
        for (i = 0; i < g_pool.nthreads; i++) {
            pthread_join(g_pool.threads[i], NULL);
        }
    }
}

/* Запуск задания на пуле: мастер будит потоки новым поколением и ждёт, пока
 * все nthreads потоков отметят завершение. При одном потоке задание
 * выполняется прямо в вызывающем потоке. */
static void pool_run(range_fn fn, void *ctx, int n)
{
    int gen;

    if (g_pool.nthreads <= 1) {
        fn(0, n, 0, ctx);
        return;
    }
    g_pool.fn = fn;
    g_pool.ctx = ctx;
    g_pool.n = n;
    g_pool.next = 0;
    g_pool.finished = 0;
    gen = g_pool.generation + 1;
    __atomic_store_n(&g_pool.generation, gen, __ATOMIC_RELEASE);
    while (__atomic_load_n(&g_pool.finished, __ATOMIC_ACQUIRE) < g_pool.nthreads) {
        __builtin_ia32_pause();
    }
}

/* ------------------------------------------------------------------ */
/*  Поток-индикатор прогресса (общая переменная под мьютексом)         */
/* ------------------------------------------------------------------ */

static pthread_mutex_t g_prog_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_prog_cv;
static int g_done = 0;    /* сколько экспериментов завершено */
static int g_total = 0;   /* всего экспериментов */

static void timespec_from_sec(double sec, struct timespec *ts)
{
    double ip = 0.0;
    double fp = modf(sec, &ip);

    ts->tv_sec = (time_t)ip;
    ts->tv_nsec = (long)(fp * 1e9);
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

/* Раз в секунду печатает процент завершения; g_done читается под мьютексом.
 * При завершении всех экспериментов мастер сигналит в g_prog_cv. */
static void *progress_main(void *arg)
{
    double next = now_sec() + 1.0;

    (void)arg;
    for (;;) {
        int done, total;
        double now;
        struct timespec ts;

        pthread_mutex_lock(&g_prog_mu);
        for (;;) {
            done = g_done;
            total = g_total;
            if (done >= total) {
                pthread_mutex_unlock(&g_prog_mu);
                return NULL;
            }
            now = now_sec();
            if (now >= next) {
                break;
            }
            timespec_from_sec(next, &ts);
            pthread_cond_timedwait(&g_prog_cv, &g_prog_mu, &ts);
        }
        pthread_mutex_unlock(&g_prog_mu);

        printf("Прогресс: %d%%\n", done * 100 / total);
        fflush(stdout);
        next += 1.0;
    }
}

/* Обновление общего счётчика прогресса под мьютексом. */
static void progress_set(int done)
{
    pthread_mutex_lock(&g_prog_mu);
    g_done = done;
    if (done >= g_total) {
        pthread_cond_broadcast(&g_prog_cv);
    }
    pthread_mutex_unlock(&g_prog_mu);
}

/* ------------------------------------------------------------------ */
/*  Элементы задачи (общие с lab3.c)                                   */
/* ------------------------------------------------------------------ */

/* Равномерное вещественное число из [lo, hi] по заданному зерну. */
static double uniform(unsigned int *seed, double lo, double hi)
{
    double u = (double)rand_r(seed) / (double)RAND_MAX;
    return lo + (hi - lo) * u;
}

/* --- Генерация, совпадающая с ЛР1 и не зависящая от числа потоков ---
 * В ЛР1 значения порождались последовательным потоком rand_r: seed = номер
 * эксперимента, сначала N вызовов для M1, затем N/2 для M2 (тот же seed).
 * В glibc один вызов rand_r -- это три шага линейного конгруэнтного
 * генератора next = next * 1103515245 + 12345 (mod 2^32). Поэтому состояние
 * перед j-м вызовом можно вычислить независимо от предыдущих (пропустить j
 * вызовов), а внутри блока вызывать обычный rand_r -- числа те же, что в ЛР1. */
#define RAND_A 1103515245u
#define RAND_C 12345u

/* Один вызов rand_r (glibc) = три шага ЛКГ. */
static unsigned int rand3(unsigned int s)
{
    s = s * RAND_A + RAND_C;
    s = s * RAND_A + RAND_C;
    s = s * RAND_A + RAND_C;
    return s;
}

/* Состояние seed после k вызовов rand_r (k >= 0): двоичное возведение
 * аффинного преобразования f(x) = m*x + b (mod 2^32) в степень k. */
static unsigned int rand_advance(unsigned int seed, long long k)
{
    unsigned int f0 = rand3(0u);
    unsigned int f1 = rand3(1u);
    unsigned int m = f1 - f0;       /* f(x) = m*x + b */
    unsigned int b = f0;
    unsigned int rm = 1u, rb = 0u;  /* накопленное f^k: x -> rm*x + rb */

    while (k > 0) {
        if (k & 1) {
            rb = m * rb + b;
            rm = m * rm;
        }
        b = m * b + b;
        m = m * m;
        k >>= 1;
    }
    return rm * seed + rb;
}

/* Просеивание вниз для пирамидальной сортировки. */
static void sift_down(double *a, long long root, long long end)
{
    while (2 * root + 1 <= end) {
        long long child = 2 * root + 1;
        long long swap_to = root;

        if (a[swap_to] < a[child]) {
            swap_to = child;
        }
        if (child + 1 <= end && a[swap_to] < a[child + 1]) {
            swap_to = child + 1;
        }
        if (swap_to == root) {
            return;
        }
        {
            double tmp = a[root];
            a[root] = a[swap_to];
            a[swap_to] = tmp;
        }
        root = swap_to;
    }
}

/* Пирамидальная сортировка по возрастанию. */
static void heap_sort(double *a, int n)
{
    long long start, end;

    if (n < 2) {
        return;
    }
    for (start = (long long)(n - 2) / 2; start >= 0; start--) {
        sift_down(a, start, (long long)n - 1);
    }
    for (end = (long long)n - 1; end > 0; end--) {
        double tmp = a[end];
        a[end] = a[0];
        a[0] = tmp;
        sift_down(a, 0, end - 1);
    }
}

/* Слияние двух отсортированных половин в out. */
static void merge_sorted(const double *a, int na, const double *b, int nb, double *out)
{
    int i = 0, j = 0, k = 0;

    while (i < na && j < nb) {
        if (a[i] <= b[j]) {
            out[k++] = a[i++];
        } else {
            out[k++] = b[j++];
        }
    }
    while (i < na) {
        out[k++] = a[i++];
    }
    while (j < nb) {
        out[k++] = b[j++];
    }
}

/* ------------------------------------------------------------------ */
/*  Задания для пула                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    double *a;
    unsigned int exp;
    long long offset;   /* позиция в потоке rand_r: 0 для M1, N для M2 */
} gen_ctx_t;

static void job_gen_m1(int lo, int hi, int tid, void *vctx)
{
    gen_ctx_t *c = (gen_ctx_t *)vctx;
    unsigned int s = rand_advance(c->exp, (long long)lo);
    int j;

    (void)tid;
    for (j = lo; j < hi; j++) {
        c->a[j] = uniform(&s, 1.0, GEN_A);
    }
}

static void job_gen_m2(int lo, int hi, int tid, void *vctx)
{
    gen_ctx_t *c = (gen_ctx_t *)vctx;
    unsigned int s = rand_advance(c->exp, c->offset + (long long)lo);
    int j;

    (void)tid;
    for (j = lo; j < hi; j++) {
        c->a[j] = uniform(&s, GEN_A, 10.0 * GEN_A);
    }
}

typedef struct {
    double *a;
} unary_ctx_t;

static void job_map_m1(int lo, int hi, int tid, void *vctx)
{
    unary_ctx_t *c = (unary_ctx_t *)vctx;
    int j;

    (void)tid;
    for (j = lo; j < hi; j++) {
        double t = c->a[j] / PI;
        c->a[j] = t * t * t;
    }
}

typedef struct {
    const double *src;
    double *dst;
} copy_ctx_t;

static void job_copy_m2(int lo, int hi, int tid, void *vctx)
{
    copy_ctx_t *c = (copy_ctx_t *)vctx;
    int j;

    (void)tid;
    for (j = lo; j < hi; j++) {
        c->dst[j] = c->src[j];
    }
}

static void job_map_m2(int lo, int hi, int tid, void *vctx)
{
    copy_ctx_t *c = (copy_ctx_t *)vctx;
    int j;

    (void)tid;
    for (j = lo; j < hi; j++) {
        double prev = (j == 0) ? 0.0 : c->src[j - 1];
        c->dst[j] = fabs(sin(c->src[j] + prev));
    }
}

typedef struct {
    double *m2;
    const double *m1;
} merge_ctx_t;

static void job_merge(int lo, int hi, int tid, void *vctx)
{
    merge_ctx_t *c = (merge_ctx_t *)vctx;
    int j;

    (void)tid;
    for (j = lo; j < hi; j++) {
        c->m2[j] = c->m1[j] * c->m2[j];
    }
}

typedef struct {
    double *a;
    int n;
} sort_ctx_t;

/* Задание на диапазон [0, 2): 0 -- первая половина, 1 -- вторая. */
static void job_sort(int lo, int hi, int tid, void *vctx)
{
    sort_ctx_t *c = (sort_ctx_t *)vctx;
    int nl = c->n / 2;
    int nr = c->n - nl;
    int k;

    (void)tid;
    for (k = lo; k < hi; k++) {
        if (k == 0) {
            heap_sort(c->a, nl);
        } else {
            heap_sort(c->a + nl, nr);
        }
    }
}

typedef struct {
    const double *a;
    double *partial;      /* частичные минимумы по потокам (partial[tid]) */
} red_min_ctx_t;

static void job_min(int lo, int hi, int tid, void *vctx)
{
    red_min_ctx_t *c = (red_min_ctx_t *)vctx;
    double mn = c->partial[tid];
    int j;

    for (j = lo; j < hi; j++) {
        double v = c->a[j];

        if (v != 0.0 && v < mn) {
            mn = v;
        }
    }
    c->partial[tid] = mn;
}

typedef struct {
    const double *a;
    double mn;
    double *partial;      /* частичные суммы по потокам (partial[tid]) */
} red_sum_ctx_t;

static void job_sum(int lo, int hi, int tid, void *vctx)
{
    red_sum_ctx_t *c = (red_sum_ctx_t *)vctx;
    double s = c->partial[tid];
    int j;

    for (j = lo; j < hi; j++) {
        double q = c->a[j] / c->mn;
        double ip = trunc(q);

        if (fmod(ip, 2.0) == 0.0) {
            s += sin(c->a[j]);
        }
    }
    c->partial[tid] = s;
}

/* ------------------------------------------------------------------ */
/*  Конвейер экспериментов                                             */
/* ------------------------------------------------------------------ */

/* Выполняет experiments экспериментов; возвращает сумму X.
 * stage[0..4]: время по этапам (Generate, Map, Merge, Sort, Reduce), с. */
static double run_experiments(int experiments, int verify, int n, int n2,
                              double *m1, double *m2, double *m2_copy, double *m2_tmp,
                              double *stage)
{
    int exp;
    double x_sum = 0.0;
    int nl = n2 / 2;
    int nr = n2 - nl;
    double partial_min[MAX_THREADS];
    double partial_sum[MAX_THREADS];

    for (exp = 0; exp < experiments; exp++) {
        gen_ctx_t gm1, gm2;
        unary_ctx_t um1;
        copy_ctx_t cp2, mm2;
        merge_ctx_t mg;
        sort_ctx_t srt;
        double ts, x;

        ts = now_sec();

        /* --- Generate: тот же поток rand_r, что в ЛР1, блоками --- */
        gm1.a = m1;
        gm1.exp = (unsigned int)exp;
        gm1.offset = 0;
        pool_run(job_gen_m1, &gm1, n);
        gm2.a = m2;
        gm2.exp = (unsigned int)exp;
        gm2.offset = (long long)n;
        pool_run(job_gen_m2, &gm2, n2);
        stage[0] += now_sec() - ts;

        ts = now_sec();
        /* --- Map M1: (x / pi)^3 --- */
        um1.a = m1;
        pool_run(job_map_m1, &um1, n);

        /* --- Копия M2 и Map M2: |sin(M2[i] + M2[i-1])| --- */
        cp2.src = m2;
        cp2.dst = m2_copy;
        pool_run(job_copy_m2, &cp2, n2);

        mm2.src = m2_copy;
        mm2.dst = m2;
        pool_run(job_map_m2, &mm2, n2);
        stage[1] += now_sec() - ts;

        ts = now_sec();
        /* --- Merge: M2[i] = M1[i] * M2[i] --- */
        mg.m2 = m2;
        mg.m1 = m1;
        pool_run(job_merge, &mg, n2);
        stage[2] += now_sec() - ts;

        ts = now_sec();
        /* --- Sort: две половины параллельно (задание [0, 2)), затем слияние --- */
        srt.a = m2;
        srt.n = n2;
        pool_run(job_sort, &srt, 2);
        merge_sorted(m2, nl, m2 + nl, nr, m2_tmp);
        stage[3] += now_sec() - ts;

        ts = now_sec();
        /* --- Reduce: минимум ненулевого, затем сумма sin по чётным --- */
        {
            int t;
            red_min_ctx_t rmin;
            double mn = INFINITY;

            for (t = 0; t < g_pool.nthreads; t++) {
                partial_min[t] = INFINITY;
            }
            rmin.a = m2_tmp;
            rmin.partial = partial_min;
            pool_run(job_min, &rmin, n2);
            for (t = 0; t < g_pool.nthreads; t++) {
                if (partial_min[t] < mn) {
                    mn = partial_min[t];
                }
            }
            x = 0.0;
            if (mn != INFINITY) {
                red_sum_ctx_t rsum;

                for (t = 0; t < g_pool.nthreads; t++) {
                    partial_sum[t] = 0.0;
                }
                rsum.a = m2_tmp;
                rsum.mn = mn;
                rsum.partial = partial_sum;
                pool_run(job_sum, &rsum, n2);
                for (t = 0; t < g_pool.nthreads; t++) {
                    x += partial_sum[t];
                }
            }
        }
        stage[4] += now_sec() - ts;

        x_sum += x;
        if (verify) {
            printf("i=%d. X = %.9f\n", exp, x);
        }
        /* общий счётчик прогресса -- под мьютексом */
        progress_set(exp + 1);
    }
    return x_sum;
}

int main(int argc, char *argv[])
{
    int n, n2, experiments;
    int verify = 0;
    double t1, t2;
    double *m1 = NULL, *m2 = NULL, *m2_copy = NULL, *m2_tmp = NULL;
    double x_sum = 0.0;
    double stage[5] = {0.0, 0.0, 0.0, 0.0, 0.0};
    const char *env;
    pthread_t prog_thread;
    pthread_condattr_t cattr;
    long ncpu;

    if (argc < 2) {
        fprintf(stderr, "usage: %s N [verify]\n", argv[0]);
        return 1;
    }
    n = atoi(argv[1]);
    if (n < 2) {
        fprintf(stderr, "N must be >= 2\n");
        return 1;
    }
    if (argc > 2 && argv[2][0] == 'v') {
        verify = 1;
    }
    experiments = verify ? VERIFY_EXPERIMENTS : EXPERIMENTS;
    n2 = n / 2;

    /* --- настройки из переменных окружения --- */
    ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    g_threads = (ncpu > 0) ? (int)ncpu : 1;
    env = getenv("LAB4_THREADS");
    if (env != NULL && atoi(env) > 0) {
        g_threads = atoi(env);
    }
    env = getenv("LAB4_SCHED");
    if (env != NULL) {
        if (strcmp(env, "dynamic") == 0) {
            g_sched = SCHED_DYNAMIC;
        } else if (strcmp(env, "guided") == 0) {
            g_sched = SCHED_GUIDED;
        } else {
            g_sched = SCHED_STATIC;
        }
    }
    env = getenv("LAB4_CHUNK");
    if (env != NULL && atoi(env) > 0) {
        g_chunk = atoi(env);
    }
    env = getenv("LAB4_AFFINITY");
    if (env != NULL && atoi(env) != 0) {
        g_affinity = 1;
    }

    fprintf(stderr, "pthreads: threads=%d, sched=%s, chunk=%d, affinity=%d\n",
            g_threads, sched_name(g_sched), g_chunk, g_affinity);

    m1 = (double *)malloc((size_t)n * sizeof(double));
    m2 = (double *)malloc((size_t)n2 * sizeof(double));
    m2_copy = (double *)malloc((size_t)n2 * sizeof(double));
    m2_tmp = (double *)malloc((size_t)n2 * sizeof(double));
    if (m1 == NULL || m2 == NULL || m2_copy == NULL || m2_tmp == NULL) {
        fprintf(stderr, "out of memory\n");
        free(m1);
        free(m2);
        free(m2_copy);
        free(m2_tmp);
        return 1;
    }

    /* условная переменная прогресса -- с монотонными часами */
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_prog_cv, &cattr);
    pthread_condattr_destroy(&cattr);

    g_done = 0;
    g_total = experiments;

    t1 = now_sec();
    if (pool_init(g_threads) != 0) {
        fprintf(stderr, "не удалось создать потоки\n");
        free(m1);
        free(m2);
        free(m2_copy);
        free(m2_tmp);
        return 1;
    }
    pthread_create(&prog_thread, NULL, progress_main, NULL);

    x_sum = run_experiments(experiments, verify, n, n2,
                            m1, m2, m2_copy, m2_tmp, stage);

    pthread_join(prog_thread, NULL);
    t2 = now_sec();
    pool_destroy();

    printf("\nN=%d. Milliseconds passed: %.3f\n", n, (t2 - t1) * 1000.0);
    printf("X (sum over %d experiments) = %.9f\n", experiments, x_sum);

    fprintf(stderr, "stage_ms: Generate=%.3f Map=%.3f Merge=%.3f Sort=%.3f Reduce=%.3f\n",
            stage[0] * 1000.0, stage[1] * 1000.0, stage[2] * 1000.0,
            stage[3] * 1000.0, stage[4] * 1000.0);

    pthread_cond_destroy(&g_prog_cv);
    free(m1);
    free(m2);
    free(m2_copy);
    free(m2_tmp);
    return 0;
}
