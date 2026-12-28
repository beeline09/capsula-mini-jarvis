// SPDX-License-Identifier: MIT
/*
 * Модель ECAPA-TDNN в чистом C: загрузка ecapa.bin и исполнение графа (см. capsula-bio.c).
 *
 * Файл ecapa.bin (экспорт export_ecapa.py): 'ECAP', версия, число узлов и тензоров; узлы —
 * операция, входы (первый — данные, остальные — константы), целые и вещественные параметры,
 * выход; тензоры — промежуточные (только форма) и константы: float32, int64, bool, веса свёрток
 * int8 с масштабом на канал. Формы фиксированы, поэтому исполнение идёт по списку; буферы
 * промежуточных тензоров освобождаются после последнего использования.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "capsula-bio.h"

#define MAXDIM 4
#define TK_INTERP 1
#define TK_F32 2
#define TK_I64 3
#define TK_BOOL 4
#define TK_INT8 5

#define BIO_NAME(n) #n,
static const char *const op_names[] = { BIO_OP(BIO_NAME) };
#undef BIO_NAME

struct tensor {
	uint8_t kind;
	int ndim, shape[MAXDIM];
	long size;
	float *f;
	uint8_t *b;
	int8_t *q;
	float *scale;
	int last_use;
};

struct node {
	uint8_t op, nin;
	uint32_t *in;
	int n_int, n_flt;
	int64_t *iv;
	float *fv;
	uint32_t out;
};

struct model {
	int n_nodes, n_tensors;
	struct node *nodes;
	struct tensor *t;
	uint32_t in_id, out_id;
};

static struct model M;
static int cur_node;
int bio_threads = 3;

/* ------------------------------------------------------------- мелочи */

void bio_die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fprintf(stderr, "capsula-bio: ");
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

static void *xmalloc(size_t n)
{
	void *p = calloc(1, n ? n : 1);

	if (!p)
		bio_die("не хватило памяти (%zu байт)", n);
	return p;
}

float *bio_alloc(size_t n)
{
	return xmalloc(n * 4 + 64);	/* запас: микроядро читает строку кусками по 8 */

}

double bio_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

const char *bio_op_name(int op)
{
	return op >= 0 && op < BIO_OP_COUNT ? op_names[op] : "?";
}

/* ----------------------------------------------------------- пул потоков */

static struct {
	void (*fn)(int index, int total, void *arg);
	void *arg;
	int total, next, done, generation;
	pthread_mutex_t mu;
	pthread_cond_t cv;
	pthread_t th[8];
	int n;
} pool;

/* С mutex в руках: разобрать задания текущего поколения. */
static void drain(void)
{
	while (pool.next < pool.total) {
		int idx = pool.next++, total = pool.total;
		void (*fn)(int, int, void *) = pool.fn;
		void *arg = pool.arg;

		pthread_mutex_unlock(&pool.mu);
		fn(idx, total, arg);
		pthread_mutex_lock(&pool.mu);
		if (++pool.done >= pool.total) {
			pool.total = 0;
			pthread_cond_broadcast(&pool.cv);
		}
	}
}

static void *worker(void *arg)
{
	int seen = 0;

	(void)arg;
	pthread_mutex_lock(&pool.mu);
	for (;;) {
		if (seen != pool.generation) {
			seen = pool.generation;
			drain();
			continue;
		}
		pthread_cond_wait(&pool.cv, &pool.mu);
	}
	return NULL;
}

void bio_pool_start(int n)
{
	int i;

	if (n < 2)
		return;
	pthread_mutex_init(&pool.mu, NULL);
	pthread_cond_init(&pool.cv, NULL);
	pool.n = n > 8 ? 8 : n;
	for (i = 0; i < pool.n; i++) {
		pthread_attr_t attr;

		if (pthread_attr_init(&attr))
			break;
		pthread_attr_setstacksize(&attr, 1024 * 1024);	/* у musl потоку дают 128 КБ — мало */
		if (pthread_create(&pool.th[i], &attr, worker, NULL))
			break;
	}
	pool.n = i;
}

/* fn(index, total) для index = 0..total-1, распределённые по потокам; главный тоже считает. */
void bio_run_parallel(void (*fn)(int index, int total, void *arg), void *arg, int total)
{
	if (total <= 1 || pool.n == 0) {
		fn(0, 1, arg);
		return;
	}
	pthread_mutex_lock(&pool.mu);
	while (pool.total)
		pthread_cond_wait(&pool.cv, &pool.mu);
	pool.fn = fn;
	pool.arg = arg;
	pool.total = total;
	pool.next = 0;
	pool.done = 0;
	pool.generation++;
	pthread_cond_broadcast(&pool.cv);
	drain();
	while (pool.total)
		pthread_cond_wait(&pool.cv, &pool.mu);
	pthread_mutex_unlock(&pool.mu);
}

/* ---------------------------------------------------------- формы */

static long shape_size(const int *shape, int ndim)
{
	long s = 1;
	int d;

	for (d = 0; d < ndim; d++)
		s *= shape[d];
	return s;
}

static void strides_of(const int *shape, int ndim, long *st)
{
	long s = 1;
	int d;

	for (d = ndim - 1; d >= 0; d--) {
		st[d] = s;
		s *= shape[d];
	}
}

static int next_index(int *idx, const int *shape, int ndim)
{
	int d;

	for (d = ndim - 1; d >= 0; d--)
		if (++idx[d] < shape[d])
			return 1;
		else
			idx[d] = 0;
	return 0;
}

/* Выход той же формы, что и вход. */
static float *out_like(struct tensor *o, const struct tensor *a)
{
	o->ndim = a->ndim;
	memcpy(o->shape, a->shape, sizeof o->shape);
	o->size = a->size;
	return o->f = bio_alloc((size_t)a->size);
}

/* Форма вещания двух входов (ранги выровнены вправо). */
static int bshape(const struct tensor *a, const struct tensor *b, int *out)
{
	int nd = a->ndim > b->ndim ? a->ndim : b->ndim, d;

	for (d = 0; d < nd; d++) {
		int oa = d - (nd - a->ndim), ob = d - (nd - b->ndim);
		int da = oa < 0 ? 1 : a->shape[oa], db = ob < 0 ? 1 : b->shape[ob];

		if (da != db && da != 1 && db != 1)
			bio_die("вещание не сходится в узле %d (%s): %d и %d (формы %d-%d-%d-%d и %d-%d-%d-%d)", cur_node,
				bio_op_name(M.nodes[cur_node].op), da, db, a->shape[0], a->shape[1], a->shape[2], a->shape[3],
				b->shape[0], b->shape[1], b->shape[2], b->shape[3]);
		out[d] = da > db ? da : db;
	}
	return nd;
}

/* Шаги тензора t, вещаемого на форму out[nd]: растянутая ось даёт шаг 0. */
static void bstrides(const struct tensor *t, const int *out, int nd, long *st)
{
	long ts[MAXDIM];
	int d;

	(void)out;
	strides_of(t->shape, t->ndim, ts);
	for (d = 0; d < nd; d++) {
		int od = d - (nd - t->ndim);

		st[d] = od < 0 || t->shape[od] == 1 ? 0 : ts[od];
	}
}

/* --------------------------------------------------------- поэлементные */

static int bio_profile;			/* BIO_TRACE: отладочные подробности */

/* Диапазон [0, n): при n не меньше min — по потокам. */
struct range {
	void (*fn)(long i0, long i1, void *arg);
	void *arg;
	long n;
};

static void range_fn(int index, int total, void *p)
{
	struct range *r = p;
	long per = (r->n + total - 1) / total, i0 = (long)index * per;

	r->fn(i0, i0 + per < r->n ? i0 + per : r->n, r->arg);
}

static void bio_for(long n, long min, void (*fn)(long i0, long i1, void *arg), void *arg)
{
	struct range r;

	r.fn = fn;
	r.arg = arg;
	r.n = n;
	if (n < min || bio_threads <= 1)
		fn(0, n, arg);
	else
		bio_run_parallel(range_fn, &r, bio_threads);
}

struct unary_arg {
	int op;
	const float *x;
	float *y, lo, hi;
};

static void unary_range(long i0, long i1, void *p)
{
	struct unary_arg *u = p;
	long i;

	if (u->op == BIO_OP_RELU) {
		for (i = i0; i < i1; i++)
			u->y[i] = u->x[i] > 0 ? u->x[i] : 0;
		return;
	}
	for (i = i0; i < i1; i++) {
		float v = u->x[i];

		switch (u->op) {
		case BIO_OP_SIGMOID: v = 1.0f / (1.0f + expf(-v)); break;
		case BIO_OP_TANH: v = tanhf(v); break;
		case BIO_OP_SQRT: v = sqrtf(v > 0 ? v : 0); break;
		default: if (v < u->lo) v = u->lo; if (v > u->hi) v = u->hi; break;
		}
		u->y[i] = v;
	}
}

static void unary(int op, const struct tensor *a, struct tensor *o, float lo, float hi)
{
	struct unary_arg u;

	u.op = op;
	u.x = a->f;
	u.y = out_like(o, a);
	u.lo = lo;
	u.hi = hi;
	bio_for(a->size, 65536, unary_range, &u);
}

/* Степень с постоянным показателем: квадрат, корень и прочее — без powf (на A53 она ~100 нс). */
static inline float pow_const(float x, float e)
{
	if (e == 2.0f)
		return x * x;
	if (e == 0.5f)
		return sqrtf(x);
	if (e == 1.0f)
		return x;
	if (e == 3.0f)
		return x * x * x;
	if (e == 0.0f)
		return 1.0f;
	return powf(x, e);
}

struct ew_arg {
	int op, nd, T, sla, slb;		/* шаги по последней оси: 1 — поэлементно, 0 — скаляр в строке */
	const int *shape;
	long *stra, *strb;			/* шаги по остальным осям (в числах) */
	const float *a, *b;
	float *y;
};

/* Внешний индекс строки r (строка — последняя ось) по остальным осям. */
static void outer_index(long r, const int *shape, int nd, int *idx)
{
	int d;

	for (d = nd - 2; d >= 0; d--) {
		idx[d] = (int)(r % shape[d]);
		r /= shape[d];
	}
}

static void ew_range(long i0, long i1, void *p)
{
	struct ew_arg *e = p;
	const int T = e->T, sla = e->sla, slb = e->slb;
	int idx[MAXDIM] = { 0 }, d, j;
	long r;

	outer_index(i0, e->shape, e->nd, idx);
	for (r = i0; r < i1; r++) {
		const float *a = e->a, *b = e->b;
		float *y = e->y + r * T, pw = b[0];

		for (d = 0; d < e->nd - 1; d++)
			a += idx[d] * e->stra[d], b += idx[d] * e->strb[d];
#define EW(OPR) do {								\
	if (sla && slb) { for (j = 0; j < T; j++) y[j] = a[j] OPR b[j]; }		\
	else if (sla) { for (j = 0; j < T; j++) y[j] = a[j] OPR b[0]; }		\
	else if (slb) { for (j = 0; j < T; j++) y[j] = a[0] OPR b[j]; }		\
	else { float v = a[0] OPR b[0]; for (j = 0; j < T; j++) y[j] = v; }		\
} while (0)
		switch (e->op) {
		case BIO_OP_ADD: EW(+); break;
		case BIO_OP_MUL: EW(*); break;
		case BIO_OP_SUB: EW(-); break;
		case BIO_OP_DIV: EW(/); break;
		default:
			if (slb)
				for (j = 0; j < T; j++)
					y[j] = powf(a[sla ? j : 0], b[j]);
			else if (sla)
				for (j = 0; j < T; j++)
					y[j] = pow_const(a[j], pw);
			else {
				float v = pow_const(a[0], pw);

				for (j = 0; j < T; j++)
					y[j] = v;
			}
		}
#undef EW
		next_index(idx, e->shape, e->nd - 1);
	}
}

static void elementwise(int op, const struct tensor *a, const struct tensor *b, struct tensor *o)
{
	int shape[MAXDIM], idx[MAXDIM] = { 0 }, nd = bshape(a, b, shape), d;
	long sa[MAXDIM], sb[MAXDIM], i;
	struct ew_arg e;

	o->ndim = nd;
	memcpy(o->shape, shape, sizeof shape);
	o->size = shape_size(shape, nd);
	o->f = bio_alloc((size_t)o->size);
	bstrides(a, shape, nd, sa);
	bstrides(b, shape, nd, sb);
	if (o->size > 0 && (sa[nd - 1] == 0 || sa[nd - 1] == 1) && (sb[nd - 1] == 0 || sb[nd - 1] == 1)) {
		/* строка (последняя ось) — сплошной цикл, вещание только через шаг 0 */
		e.op = op;
		e.nd = nd;
		e.T = shape[nd - 1];
		e.sla = (int)sa[nd - 1];
		e.slb = (int)sb[nd - 1];
		e.shape = shape;
		e.stra = sa;
		e.strb = sb;
		e.a = a->f;
		e.b = b->f;
		e.y = o->f;
		bio_for(o->size / e.T, 64, ew_range, &e);
		return;
	}
	for (i = 0; i < o->size; i++) {
		long ia = 0, ib = 0;
		float x, y;

		for (d = 0; d < nd; d++)
			ia += idx[d] * sa[d], ib += idx[d] * sb[d];
		x = a->f[ia];
		y = b->f[ib];
		switch (op) {
		case BIO_OP_ADD: o->f[i] = x + y; break;
		case BIO_OP_MUL: o->f[i] = x * y; break;
		case BIO_OP_SUB: o->f[i] = x - y; break;
		case BIO_OP_DIV: o->f[i] = x / y; break;
		default: o->f[i] = powf(x, y); break;
		}
		next_index(idx, shape, nd);
	}
}

struct where_arg {
	int nd, T, slc, slx, sly;
	const int *shape;
	long *strc, *strx, *stry;
	const uint8_t *c;
	const float *x, *y;
	float *o;
};

static void where_range(long i0, long i1, void *p)
{
	struct where_arg *w = p;
	const int T = w->T;
	int idx[MAXDIM] = { 0 }, d, j;
	long r;

	outer_index(i0, w->shape, w->nd, idx);
	for (r = i0; r < i1; r++) {
		const uint8_t *c = w->c;
		const float *x = w->x, *y = w->y;
		float *o = w->o + r * T;

		for (d = 0; d < w->nd - 1; d++)
			c += idx[d] * w->strc[d], x += idx[d] * w->strx[d], y += idx[d] * w->stry[d];
		if (w->slc) {
			if (w->slx && w->sly)
				for (j = 0; j < T; j++)
					o[j] = c[j] ? x[j] : y[j];
			else if (w->slx)
				for (j = 0; j < T; j++)
					o[j] = c[j] ? x[j] : y[0];
			else if (w->sly)
				for (j = 0; j < T; j++)
					o[j] = c[j] ? x[0] : y[j];
			else
				for (j = 0; j < T; j++)
					o[j] = c[j] ? x[0] : y[0];
		} else {
			const float *sel = c[0] ? x : y;

			if (w->slx == w->sly)
				memcpy(o, sel, (size_t)T * 4);
			else
				for (j = 0; j < T; j++)
					o[j] = c[0] ? x[w->slx ? j : 0] : y[w->sly ? j : 0];
		}
		next_index(idx, w->shape, w->nd - 1);
	}
}

static void op_where(const struct node *n, struct tensor *o)
{
	struct tensor *c = &M.t[n->in[0]], *x = &M.t[n->in[1]], *y = &M.t[n->in[2]];	/* Where(cond, X, Y) */
	int shape[MAXDIM], idx[MAXDIM] = { 0 }, nd, d;
	long sx[MAXDIM], sy[MAXDIM], sc[MAXDIM], i;

	nd = x->ndim > y->ndim ? x->ndim : y->ndim;
	nd = c->ndim > nd ? c->ndim : nd;
	for (d = 0; d < nd; d++) {
		int ox = d - (nd - x->ndim), oy = d - (nd - y->ndim), oc = d - (nd - c->ndim);
		int dx = ox < 0 ? 1 : x->shape[ox], dy = oy < 0 ? 1 : y->shape[oy], dc = oc < 0 ? 1 : c->shape[oc];

		if ((dx != dy && dx != 1 && dy != 1) || (dx != dc && dx != 1 && dc != 1) || (dy != dc && dy != 1 && dc != 1))
			bio_die("Where в узле %d: формы не согласуются", cur_node);
		shape[d] = dx > dy ? (dx > dc ? dx : dc) : (dy > dc ? dy : dc);
	}
	o->ndim = nd;
	memcpy(o->shape, shape, sizeof shape);
	o->size = shape_size(shape, nd);
	o->f = bio_alloc((size_t)o->size);
	bstrides(x, shape, nd, sx);
	bstrides(y, shape, nd, sy);
	bstrides(c, shape, nd, sc);
	if (o->size > 0 && sc[nd - 1] <= 1 && sx[nd - 1] <= 1 && sy[nd - 1] <= 1) {
		struct where_arg w;

		w.nd = nd;
		w.T = shape[nd - 1];
		w.slc = (int)sc[nd - 1];
		w.slx = (int)sx[nd - 1];
		w.sly = (int)sy[nd - 1];
		w.shape = shape;
		w.strc = sc;
		w.strx = sx;
		w.stry = sy;
		w.c = c->b;
		w.x = x->f;
		w.y = y->f;
		w.o = o->f;
		bio_for(o->size / w.T, 64, where_range, &w);
		return;
	}
	bstrides(x, shape, nd, sx);
	bstrides(y, shape, nd, sy);
	bstrides(c, shape, nd, sc);
	for (i = 0; i < o->size; i++) {
		long ix = 0, iy = 0, ic = 0;

		for (d = 0; d < nd; d++)
			ix += idx[d] * sx[d], iy += idx[d] * sy[d], ic += idx[d] * sc[d];
		o->f[i] = c->b[ic] ? x->f[ix] : y->f[iy];
		next_index(idx, shape, nd);
	}
}

/* -------------------------------------------------------------- свёртка */

#ifndef VC
#define VC 8				/* плитка по кадрам (2 вектора NEON) */
#endif
#ifndef KC
#define KC 128				/* строк col в блоке по j */
#endif

struct conv_arg {
	const float *x, *bias, *wf, *scale;
	const int8_t *wq;
	float *pk;			/* вход плитками по 8 кадров: [плитка][строка j][q], хвост добит нулями */
	float *out;			/* [Cout][Tout] */
	int cin, cout, k, tin, tout, toutp, K, stride, pb, dil;
};

/* Упаковка входа свёртки: строка j = ic*k + kk (входной «канал» с номером шага ядра kk),
 * в плитке подряд все строки — чтобы микроядро читало память последовательно. */
static void pack_rows(int index, int total, void *arg)
{
	struct conv_arg *c = arg;
	int rows = (c->K + total - 1) / total, j0 = index * rows, j1 = j0 + rows < c->K ? j0 + rows : c->K, j, t, q;

	for (j = j0; j < j1; j++) {
		int ic = j / c->k, kk = j - ic * c->k;

		for (t = 0; t < c->tout; t += VC) {
			int n = c->tout - t < VC ? c->tout - t : VC;
			float *dst = c->pk + ((long)(t / VC) * c->K + j) * VC;

			q = 0;
			if (c->k == 1 && c->stride == 1 && c->pb == 0 && t + n <= c->tin) {
				memcpy(dst, c->x + (long)ic * c->tin + t, (size_t)n * 4);
				q = n;
			} else {
				for (; q < n; q++) {
					int pos = (t + q) * c->stride - c->pb + kk * c->dil;

					dst[q] = pos >= 0 && pos < c->tin ? c->x[(long)ic * c->tin + pos] : 0.0f;
				}
			}
			for (; q < VC; q++)
				dst[q] = 0.0f;
		}
	}
}

/* Свёртка 1D как матричное умножение: out[oc][t] = bias[oc] + sum_j W[oc][j] * col[j][t].
 * col упакован плитками по 8 кадров подряд (pack_rows): при шаге 832 байта между строками
 * процессор без предвыборки ждал память дольше самих умножений. Умножение блочное:
 *   внешний цикл — блоки по j (KC строк col: KC × Toutp × 4 ≈ 100 КБ, живут в кэше L2);
 *   внутри — блоки строк весов по 8 и столбцовые плитки по 8;
 *   микроядро — 8 строк × 8 столбцов: накопители в NEON-регистрах, на каждый j две векторные
 *   загрузки столбца и 8 скаляров весов (A53: 2 NEON-конвейера → ~6 MAC за такт на поток).
 * Веса восстанавливаются из int8 блоками 8 × KC. Другие платформы — скалярное микроядро. */

#ifdef __aarch64__
#include <arm_neon.h>

/* Микроядро (R строк × 8 столбцов) — обязательно отдельной функцией и без массивов:
 * внутри большой conv_rows компилятор не держал 16 накопителей в регистрах и на каждом шаге
 * перегружал их через стек, из-за чего ядро считало вдвое медленнее (1,2 вместо 2,1 GMAC/s
 * на поток). Накопители — явные переменные a0I/a1I (строка I, половины столбцов), строки
 * развёрнуты списком. */
#define ZERO(I)	float32x4_t a0##I = vdupq_n_f32(0.0f), a1##I = vdupq_n_f32(0.0f);	/* смещение уже в выходе */
#define ACC(I) { float w = wblk[I * KC + j]; a0##I = vfmaq_n_f32(a0##I, b0, w); a1##I = vfmaq_n_f32(a1##I, b1, w); }
#define STORE(I) { float *orow = out + (long)(b + I) * tout + t; int n = (int)(tout - t);			\
	if (n >= VC) {											\
		vst1q_f32(orow, vaddq_f32(vld1q_f32(orow), a0##I));				\
		vst1q_f32(orow + 4, vaddq_f32(vld1q_f32(orow + 4), a1##I));			\
	} else {											\
		float t0[VC];									\
		vst1q_f32(t0, a0##I);							\
		vst1q_f32(t0 + 4, a1##I);						\
		for (q = 0; q < n; q++)							\
			orow[q] += t0[q];						\
	} }

#define DEFINE_KERNEL(ROWS, NAME)									\
static void __attribute__((noinline))								\
NAME(const float *col, long K, int kk, int t, const float *wblk, float *out, long tout, int b)	\
{												\
	int j, q;						/* col — база строк блока по j */	\
	ROWS(ZERO)										\
	for (j = 0; j < kk; j++) {								\
		const float *br = col + ((long)(t / VC) * K + j) * VC;			\
		float32x4_t b0 = vld1q_f32(br), b1 = vld1q_f32(br + 4);			\
		ROWS(ACC)									\
	}											\
	ROWS(STORE)										\
}

#define ROWS8(D) D(0) D(1) D(2) D(3) D(4) D(5) D(6) D(7)
#define ROWS4(D) D(0) D(1) D(2) D(3)
DEFINE_KERNEL(ROWS8, kernel8)
DEFINE_KERNEL(ROWS4, kernel4)

/* 1–3, 5–7 строк — только в хвосте разбиения по потокам, по одной строке за проход. */
static void __attribute__((noinline))
kernelN(int nr, const float *col, long K, int kk, int t, const float *wblk, float *out, long tout, int b)
{
	int r, j, q;

	for (r = 0; r < nr; r++) {
		float32x4_t a0 = vdupq_n_f32(0.0f), a1 = vdupq_n_f32(0.0f);
		float *orow = out + (long)(b + r) * tout + t;
		int n = (int)(tout - t);
		float32x4_t c0, c1;

		for (j = 0; j < kk; j++) {
			const float *br = col + ((long)(t / VC) * K + j) * VC;
			float32x4_t b0 = vld1q_f32(br), b1 = vld1q_f32(br + 4);
			float w = wblk[r * KC + j];

			a0 = vfmaq_n_f32(a0, b0, w);
			a1 = vfmaq_n_f32(a1, b1, w);
		}
		if (n < VC) {
			float t0[VC];

			vst1q_f32(t0, a0);
			vst1q_f32(t0 + 4, a1);
			for (q = 0; q < n; q++)
				orow[q] += t0[q];
			continue;
		}
		c0 = vld1q_f32(orow);
		c1 = vld1q_f32(orow + 4);
		vst1q_f32(orow, vaddq_f32(c0, a0));
		vst1q_f32(orow + 4, vaddq_f32(c1, a1));
	}
}

#define KCALL(NAME, OFF) NAME(col, K, kk, t, wblk + (OFF) * KC, out, c->tout, b + (OFF))
#define MICRO8(R, OFF) do {				\
	if ((R) == 8)						\
		KCALL(kernel8, (OFF));				\
	else if ((R) == 4)					\
		KCALL(kernel4, (OFF));				\
	else							\
		kernelN((R), col, K, kk, t, wblk + (OFF) * KC, out, c->tout, b + (OFF));	\
} while (0)
#else
#define MICRO8(R, OFF) do {												\
	float acc[R][VC], bv[VC];						\
	for (r = 0; r < R; r++)							\
		for (q = 0; q < VC; q++)					\
			acc[r][q] = 0.0f;						\
	for (j = 0; j < kk; j++) {						\
		const float *br = col + ((long)(t / VC) * K + j) * VC;			\
		for (q = 0; q < VC; q++)					\
			bv[q] = br[q];					\
		for (r = 0; r < R; r++) {					\
			float w = wblk[((OFF) + r) * KC + j];			\
			for (q = 0; q < VC; q++)				\
				acc[r][q] += w * bv[q];			\
		}								\
	}									\
	for (r = 0; r < R; r++)							\
		for (q = 0; q < VC && t + q < c->tout; q++)			\
			c->out[(long)(b + OFF + r) * c->tout + t + q] += acc[r][q];	\
} while (0)
#endif

#define BLOCK(nr) do {								\
	switch (nr) {		/* неполный блок строк — двумя частями со сдвигом OFF */	\
	case 8: MICRO8(8, 0); break;						\
	case 7: MICRO8(4, 0); MICRO8(3, 4); break;				\
	case 6: MICRO8(4, 0); MICRO8(2, 4); break;				\
	case 5: MICRO8(4, 0); MICRO8(1, 4); break;				\
	case 4: MICRO8(4, 0); break;						\
	case 3: MICRO8(3, 0); break;						\
	case 2: MICRO8(2, 0); break;						\
	default: MICRO8(1, 0); break;						\
	}									\
} while (0)

/* Накопители (bias + произведения) — прямо в выходе. Порядок обхода: группа из RB строк —
 * снаружи, блоки по j — внутри: выход группы (RB × Tout × 4 ≈ 26 КБ) живёт в L1, пока по нему
 * проходит весь K. При обратном порядке (блоки j снаружи) выход перечитывался из памяти
 * K/KC раз, и на 3072-канальной свёртке упор был в пропускную способность памяти. */
#define RB 16

/* BIO_TRACE: доля времени потока 0 на восстановлении весов и в микроядре */
static double prof_deq, prof_kern;

static void conv_rows(int index, int total, void *arg)
{
	struct conv_arg *c = arg;
	int rows = (c->cout + total - 1) / total;
	int b0 = index * rows, b1 = b0 + rows < c->cout ? b0 + rows : c->cout, K = c->cin * c->k;
	float *out = c->out, *wgrp;
	double tp = 0;
	int bg, r0, oc, j, t, kb, kk;
#ifndef __aarch64__
	int r, q;
#endif

	if (b0 >= b1)
		return;
	wgrp = xmalloc((size_t)RB * KC * 4);
	for (bg = b0; bg < b1; bg += RB) {
		int ge = bg + RB < b1 ? bg + RB : b1;

		for (oc = bg; oc < ge; oc++)
			for (t = 0; t < c->tout; t++)
				out[(long)oc * c->tout + t] = c->bias ? c->bias[oc] : 0.0f;
		for (kb = 0; kb < K; kb += KC) {
			kk = K - kb < KC ? K - kb : KC;
			const float *col = c->pk + (long)kb * VC;		/* база строк блока; своя плитка t — своя строка */

			if (index == 0 && bio_profile)
				tp = bio_now();
			for (oc = bg; oc < ge; oc++)
				for (j = 0; j < kk; j++)
					wgrp[(oc - bg) * KC + j] = c->wq ? (float)c->wq[(long)oc * K + kb + j] * c->scale[oc]
						: c->wf[(long)oc * K + kb + j];
			if (index == 0 && bio_profile) {
				prof_deq += bio_now() - tp;
				tp = bio_now();
			}
			for (r0 = bg; r0 < ge; r0 += 8) {
				int b = r0;			/* подблок из ≤ 8 строк: его база и его строки весов — для BLOCK */
				float *wblk = wgrp + (long)(r0 - bg) * KC;
				int nr = ge - r0 < 8 ? ge - r0 : 8;

				for (t = 0; t < c->toutp; t += VC)
					BLOCK(nr);
			}
			if (index == 0 && bio_profile)
				prof_kern += bio_now() - tp;
		}
	}
	free(wgrp);
}

static void op_conv(const struct node *n, struct tensor *o)
{
	struct tensor *x = &M.t[n->in[0]], *w = &M.t[n->in[1]];
	struct conv_arg c;
	int k = w->shape[2], dil = (int)n->iv[1], stride = (int)n->iv[2], pb = (int)n->iv[3], pa = (int)n->iv[4];
	int tout, toutp, cin = x->shape[1], cout = w->shape[0];

	if (n->iv[0] != 1 || x->ndim != 3 || w->ndim != 3 || w->shape[1] != cin || dil < 1 || stride < 1)
		bio_die("свёртка: неподдерживаемая конфигурация");
	tout = (x->shape[2] + pb + pa - dil * (k - 1) - 1) / stride + 1;
	if (tout < 1)
		bio_die("свёртка: пустой выход");
	toutp = (tout + VC - 1) & ~(VC - 1);
	o->ndim = 3;
	o->shape[0] = 1;
	o->shape[1] = cout;
	o->shape[2] = tout;
	o->size = (long)cout * tout;
	memset(&c, 0, sizeof c);
	c.x = x->f;
	c.cin = cin;
	c.cout = cout;
	c.k = k;
	c.tin = x->shape[2];
	c.tout = tout;
	c.toutp = toutp;
	c.K = cin * k;
	c.stride = stride;
	c.pb = pb;
	c.dil = dil;
	c.bias = n->nin > 2 ? M.t[n->in[2]].f : NULL;
	c.wq = w->kind == TK_INT8 ? w->q : NULL;
	c.wf = w->kind == TK_F32 ? w->f : NULL;
	c.scale = w->scale;
	c.out = o->f = bio_alloc((size_t)o->size);
	c.pk = bio_alloc((long)c.K * toutp);
	bio_run_parallel(pack_rows, &c, c.K >= 512 ? bio_threads : 1);
	bio_run_parallel(conv_rows, &c, cout >= 64 ? bio_threads : 1);
	if (bio_profile)
		fprintf(stderr, "  свёртка %d→%d: веса %.0f мс, ядро %.0f мс\n", cin, cout, prof_deq * 1000, prof_kern * 1000);
	free(c.pk);
}

/* ----------------------------------------------------------- прочие */

/* Заполнение по краям: mode 0 — константа, 1 — отражение (без повтора края), 2 — край. */
struct pad_arg {
	const float *x;
	float *y;
	float val;
	int tin, tout, pl, pr, mode;
};

/* одна строка (последняя ось) с полями */
static void pad_rows(long i0, long i1, void *p)
{
	struct pad_arg *a = p;
	long r;
	int j;

	for (r = i0; r < i1; r++) {
		const float *x = a->x + r * a->tin;
		float *y = a->y + r * a->tout;

		if (a->mode == 0) {
			for (j = 0; j < a->pl; j++)
				y[j] = a->val;
			for (j = 0; j < a->pr; j++)
				y[a->pl + a->tin + j] = a->val;
		} else if (a->mode == 2) {
			for (j = 0; j < a->pl; j++)
				y[j] = x[0];
			for (j = 0; j < a->pr; j++)
				y[a->pl + a->tin + j] = x[a->tin - 1];
		} else {
			for (j = 0; j < a->pl; j++)
				y[j] = x[a->pl - j];
			for (j = 0; j < a->pr; j++)
				y[a->pl + a->tin + j] = x[a->tin - 2 - j];
		}
		memcpy(y + a->pl, x, (size_t)a->tin * 4);
	}
}

static void op_pad(const struct node *n, struct tensor *o)
{
	struct tensor *a = &M.t[n->in[0]];
	int mode = (int)n->iv[0], d, pb[MAXDIM], pa[MAXDIM], idx[MAXDIM] = { 0 }, last_only = 1;
	long sa[MAXDIM], so[MAXDIM], i;

	for (d = 0; d < a->ndim; d++)
		pb[d] = (int)n->iv[1 + d], pa[d] = (int)n->iv[1 + a->ndim + d];
	o->ndim = a->ndim;
	for (d = 0; d < a->ndim; d++)
		o->shape[d] = a->shape[d] + pb[d] + pa[d];
	o->size = shape_size(o->shape, o->ndim);
	o->f = bio_alloc((size_t)o->size);
	/* быстрый путь: поля только по последней оси — построчное копирование */
	for (d = 0; d < a->ndim - 1; d++)
		if (pb[d] || pa[d])
			last_only = 0;
	if (last_only && a->shape[a->ndim - 1] > 1 && pb[a->ndim - 1] < a->shape[a->ndim - 1]
	    && pa[a->ndim - 1] < a->shape[a->ndim - 1]) {
		struct pad_arg p;

		p.x = a->f;
		p.y = o->f;
		p.val = n->fv[0];
		p.tin = a->shape[a->ndim - 1];
		p.tout = p.tin + pb[a->ndim - 1] + pa[a->ndim - 1];
		p.pl = pb[a->ndim - 1];
		p.pr = pa[a->ndim - 1];
		p.mode = mode;
		bio_for(a->size / p.tin, 16, pad_rows, &p);
		return;
	}
	if (mode == 0)
		for (i = 0; i < o->size; i++)
			o->f[i] = n->fv[0];
	strides_of(a->shape, a->ndim, sa);
	strides_of(o->shape, o->ndim, so);
	for (i = 0; i < o->size; i++) {
		long ia = 0;
		int inside = 1;

		for (d = 0; d < a->ndim; d++) {
			int c = idx[d] - pb[d];

			if (c < 0 || c >= a->shape[d]) {
				inside = 0;
				if (mode == 1) {		/* отражение: индекс «отскакивает» от края */
					int T = a->shape[d];

					c = c < 0 ? -c : 2 * T - 2 - c;
					c = ((c % (2 * T - 2)) + 2 * T - 2) % (2 * T - 2);
					if (c >= T)
						c = 2 * T - 2 - c;
				} else if (mode == 2) {
					c = c < 0 ? 0 : a->shape[d] - 1;
				} else {
					break;
				}
			}
			ia += c * sa[d];
		}
		if (inside || mode != 0)
			o->f[i] = a->f[ia];
		next_index(idx, o->shape, o->ndim);
	}
}

struct slice_arg {
	const float *x;
	float *y;
	long arow, orow;			/* длины строки источника и выхода в числах */
	long off;				/* смещение первой строки источника */
	long blk;				/* длина копируемого куска */
};

static void slice_rows(long i0, long i1, void *p)
{
	struct slice_arg *a = p;
	long i;

	for (i = i0; i < i1; i++)
		memcpy(a->y + i * a->orow, a->x + i * a->arow + a->off, (size_t)a->blk * 4);
}

static void op_slice(const struct node *n, struct tensor *o)
{
	struct tensor *a = &M.t[n->in[0]];
	int cnt = (int)n->iv[0], st[MAXDIM] = { 0 }, sp[MAXDIM], d, q, idx[MAXDIM] = { 0 }, cut = -1;
	long sa[MAXDIM], i;

	for (d = 0; d < a->ndim; d++)
		sp[d] = 1;
	memcpy(o->shape, a->shape, sizeof o->shape);
	o->ndim = a->ndim;
	for (q = 0; q < cnt; q++) {
		int axis = (int)n->iv[1 + q * 4 + 2], s = (int)n->iv[1 + q * 4], e = (int)n->iv[1 + q * 4 + 1], p = (int)n->iv[1 + q * 4 + 3];

		if (axis < 0)
			axis += a->ndim;
		if (axis < 0 || axis >= a->ndim || !p)
			bio_die("Slice: неверная ось или шаг");
		if (s < 0)
			s += a->shape[axis];
		if (e < 0)
			e += a->shape[axis];
		if (s < 0)
			s = 0;
		if (e > a->shape[axis])
			e = a->shape[axis];
		st[axis] = s;
		sp[axis] = p;
		o->shape[axis] = p > 0 ? (e > s ? (e - s + p - 1) / p : 0) : (s > e ? (s - e - p - 1) / -p : 0);
	}
	o->size = shape_size(o->shape, o->ndim);
	o->f = bio_alloc((size_t)o->size);
	/* быстрый путь: шаг 1 и отрезано не больше чем по одной оси — копирование строк */
	for (d = 0; d < a->ndim; d++)
		if (sp[d] != 1)
			cut = -2;
		else if (st[d] != 0 || o->shape[d] != a->shape[d])
			cut = cut >= 0 ? -2 : d;
	if (cut != -2 && o->size > 0) {
		struct slice_arg s;

		s.x = a->f;
		s.y = o->f;
		s.arow = s.orow = s.blk = o->size > 0 ? 1 : 0;
		for (d = cut < 0 ? a->ndim - 1 : cut; d < a->ndim; d++) {
			s.arow *= a->shape[d];
			s.orow *= o->shape[d];
			s.blk *= o->shape[d];
		}
		s.off = cut < 0 ? 0 : st[cut] * (s.blk / o->shape[cut]);
		bio_for(o->size / s.blk, 64, slice_rows, &s);
		return;
	}
	strides_of(a->shape, a->ndim, sa);
	for (i = 0; i < o->size; i++) {
		long ia = 0;

		for (d = 0; d < o->ndim; d++)
			ia += (st[d] + idx[d] * sp[d]) * sa[d];
		o->f[i] = a->f[ia];
		next_index(idx, o->shape, o->ndim);
	}
}

struct reduce_arg {
	const struct tensor *a;
	struct tensor *o;
};

/* сумма по последней оси: out[i] = сумма j из a[i*inner + j] */
static void reduce_last(long i0, long i1, void *p)
{
	struct reduce_arg *r = p;
	const struct tensor *a = r->a;
	long i, j, inner = a->shape[a->ndim - 1];

	for (i = i0; i < i1; i++) {
		float s = 0.0f;

		for (j = 0; j < inner; j++)
			s += a->f[i * inner + j];
		r->o->f[i] = s;
	}
}

/* сумма по каналам [1, C, T]: out[t] = сумма c из a[c*T + t] (порядок суммирования как в общем пути) */
static void reduce_chan(long i0, long i1, void *p)
{
	struct reduce_arg *r = p;
	const struct tensor *a = r->a;
	long c, t, T = a->shape[2];

	for (t = i0; t < i1; t++) {
		float s = 0.0f;

		for (c = 0; c < a->shape[1]; c++)
			s += a->f[c * T + t];
		r->o->f[t] = s;
	}
}

static void op_reduce(const struct node *n, struct tensor *o)
{
	struct tensor *a = &M.t[n->in[0]];
	int keep = (int)n->iv[0], red[MAXDIM] = { 0 }, pos[MAXDIM], d, q, nred = 0;
	int idx[MAXDIM] = { 0 };
	long so[MAXDIM], i;

	for (q = 1; q < n->n_int; q++) {
		int axis = (int)n->iv[q];

		if (axis < 0)
			axis += a->ndim;
		if (axis < 0 || axis >= a->ndim)
			bio_die("ReduceSum: ось вне формы");
		red[axis] = 1;
	}
	for (d = 0; d < a->ndim; d++)
		nred += red[d];
	o->ndim = 0;
	for (d = 0; d < a->ndim; d++) {
		pos[d] = o->ndim;
		if (!red[d] || keep)
			o->shape[o->ndim++] = red[d] ? 1 : a->shape[d];
	}
	o->size = shape_size(o->shape, o->ndim);
	o->f = bio_alloc((size_t)o->size);
	/* быстрые пути: единственная ось свёртки — последняя либо каналы [1, C, T] */
	if (nred == 1 && red[a->ndim - 1]) {
		struct reduce_arg r;

		r.a = a;
		r.o = o;
		bio_for(a->size / a->shape[a->ndim - 1], 64, reduce_last, &r);
		return;
	}
	if (nred == 1 && a->ndim == 3 && red[1] && a->shape[0] == 1) {
		struct reduce_arg r;

		r.a = a;
		r.o = o;
		bio_for(a->shape[2], 8, reduce_chan, &r);
		return;
	}
	strides_of(o->shape, o->ndim, so);
	for (i = 0; i < a->size; i++) {
		long io = 0;

		for (d = 0; d < a->ndim; d++)
			if (!red[d])
				io += idx[d] * so[pos[d]];
		o->f[io] += a->f[i];
		next_index(idx, a->shape, a->ndim);
	}
}

static void op_concat(const struct node *n, struct tensor *o)
{
	struct tensor *a0 = &M.t[n->in[0]];
	int axis = (int)n->iv[0], k, d, outer = 1, inner = 1, off = 0;

	if (axis < 0)
		axis += a0->ndim;
	for (d = 0; d < axis; d++)
		outer *= a0->shape[d];
	for (d = axis + 1; d < a0->ndim; d++)
		inner *= a0->shape[d];
	memcpy(o->shape, a0->shape, sizeof o->shape);
	o->ndim = a0->ndim;
	o->shape[axis] = 0;
	for (k = 0; k < n->nin; k++)
		o->shape[axis] += M.t[n->in[k]].shape[axis];
	o->size = shape_size(o->shape, o->ndim);
	o->f = bio_alloc((size_t)o->size);
	for (k = 0; k < n->nin; k++) {
		struct tensor *a = &M.t[n->in[k]];
		int i;

		for (i = 0; i < outer; i++)
			memcpy(o->f + (long)i * o->shape[axis] * inner + (long)off * inner,
			       a->f + (long)i * a->shape[axis] * inner, (size_t)a->shape[axis] * inner * 4);
		off += a->shape[axis];
	}
}

static void op_axes(int op, const struct node *n, struct tensor *o)
{
	struct tensor *a = &M.t[n->in[0]];
	int d, q;

	memcpy(o->shape, a->shape, sizeof o->shape);
	o->ndim = a->ndim;
	for (q = 0; q < n->n_int; q++) {
		int axis = (int)n->iv[q];

		if (axis < 0)
			axis += o->ndim;
		if (axis < 0 || axis > o->ndim)
			bio_die("Unsqueeze/Squeeze: ось вне формы");
		if (op == BIO_OP_UNSQUEEZE) {
			for (d = o->ndim; d > axis; d--)
				o->shape[d] = o->shape[d - 1];
			o->shape[axis] = 1;
			o->ndim++;
		} else {
			if (o->shape[axis] != 1)
				bio_die("Squeeze: ось не единичная");
			for (d = axis; d < o->ndim - 1; d++)
				o->shape[d] = o->shape[d + 1];
			o->ndim--;
		}
	}
	o->size = a->size;
	o->f = bio_alloc((size_t)o->size);
	memcpy(o->f, a->f, (size_t)o->size * 4);
}

static void op_transpose(const struct node *n, struct tensor *o)
{
	struct tensor *a = &M.t[n->in[0]];
	int idx[MAXDIM] = { 0 }, d;
	long so[MAXDIM], i;

	for (d = 0; d < a->ndim; d++)
		o->shape[d] = a->shape[n->iv[d]];
	o->ndim = a->ndim;
	o->size = a->size;
	o->f = bio_alloc((size_t)o->size);
	strides_of(o->shape, o->ndim, so);
	for (i = 0; i < a->size; i++) {
		long io = 0;

		for (d = 0; d < a->ndim; d++)
			io += idx[d] * so[n->iv[d]];
		o->f[io] = a->f[i];
		next_index(idx, a->shape, a->ndim);
	}
}

struct tile_arg {
	const float *x;
	float *y;
	long blk;				/* копируемый блок */
	int rep;
};

static void tile_copy(long i0, long i1, void *p)
{
	struct tile_arg *a = p;
	long i;

	for (i = i0; i < i1; i++)
		memcpy(a->y + i * a->blk, a->x + (i / a->rep) * a->blk, (size_t)a->blk * 4);
}

static void op_tile(const struct node *n, struct tensor *o)
{
	struct tensor *a = &M.t[n->in[0]];
	int idx[MAXDIM] = { 0 }, d, ax = -1, ntiled = 0;
	long sa[MAXDIM], i;

	for (d = 0; d < a->ndim; d++) {
		o->shape[d] = a->shape[d] * (int)n->iv[d];
		if (n->iv[d] != 1) {
			ax = d;
			ntiled++;
		}
	}
	o->ndim = a->ndim;
	o->size = shape_size(o->shape, o->ndim);
	o->f = bio_alloc((size_t)o->size);
	/* быстрый путь: размножена не больше чем одна ось — повторяющиеся блоки подряд */
	if (ntiled <= 1) {
		struct tile_arg t;

		t.x = a->f;
		t.y = o->f;
		t.rep = ntiled ? (int)n->iv[ax] : 1;
		t.blk = a->size;
		if (ntiled) {				/* блок — вся размножаемая ось вместе с внутренними */
			t.blk = 1;
			for (d = ax; d < a->ndim; d++)
				t.blk *= a->shape[d];
		}
		bio_for(o->size / t.blk, 64, tile_copy, &t);
		return;
	}
	strides_of(a->shape, a->ndim, sa);
	for (i = 0; i < o->size; i++) {
		long ia = 0;

		for (d = 0; d < a->ndim; d++)
			ia += idx[d] % a->shape[d] * sa[d];
		o->f[i] = a->f[ia];
		next_index(idx, o->shape, o->ndim);
	}
}

struct soft_arg {
	const float *x;
	float *y;
	int axis_len, inner;
};

/* по одному вектору softmax на итерацию */
static void soft_rows(long i0, long i1, void *p)
{
	struct soft_arg *a = p;
	long i, j;

	for (i = i0; i < i1; i++) {
		const float *x = a->x + (long)(i / a->inner) * a->axis_len * a->inner + i % a->inner;
		float *z = a->y + (x - a->x);
		float mx = -1e30f, sum = 0.0f;

		for (j = 0; j < a->axis_len; j++)
			if (x[j * a->inner] > mx)
				mx = x[j * a->inner];
		for (j = 0; j < a->axis_len; j++) {
			z[j * a->inner] = expf(x[j * a->inner] - mx);
			sum += z[j * a->inner];
		}
		for (j = 0; j < a->axis_len; j++)
			z[j * a->inner] /= sum;
	}
}

static void op_softmax(const struct node *n, struct tensor *o)
{
	struct tensor *a = &M.t[n->in[0]];
	int axis = (int)n->iv[0], outer = 1, inner = 1, d;
	struct soft_arg s;

	s.y = out_like(o, a);
	if (axis < 0)
		axis += a->ndim;
	for (d = 0; d < axis; d++)
		outer *= a->shape[d];
	for (d = axis + 1; d < a->ndim; d++)
		inner *= a->shape[d];
	s.x = a->f;
	s.axis_len = a->shape[axis];
	s.inner = inner;
	bio_for((long)outer * inner, 16, soft_rows, &s);
}

static void op_bn(const struct node *n, struct tensor *o)
{
	struct tensor *a = &M.t[n->in[0]];
	const float *scale = M.t[n->in[1]].f, *bias = M.t[n->in[2]].f, *mean = M.t[n->in[3]].f, *var = M.t[n->in[4]].f;
	int ch = a->shape[1], c, spatial = 1, d;
	float *y = out_like(o, a);
	long i;

	for (d = 2; d < a->ndim; d++)
		spatial *= a->shape[d];
	for (c = 0; c < ch; c++) {
		float g = scale[c] / sqrtf(var[c] + n->fv[0]), b = bias[c] - mean[c] * g;

		for (i = 0; i < spatial; i++)
			y[(long)c * spatial + i] = a->f[(long)c * spatial + i] * g + b;
	}
}

/* ------------------------------------------------------------- загрузка */

static uint8_t *read_all(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	size_t cap = 1 << 16, n = 0;
	uint8_t *buf = xmalloc(cap);

	if (!f)
		bio_die("не открыть %s: %s", path, strerror(errno));
	for (;;) {
		size_t r;

		if (n == cap) {
			uint8_t *nb = realloc(buf, cap *= 2);

			if (!nb)
				bio_die("не хватило памяти");
			buf = nb;
		}
		r = fread(buf + n, 1, cap - n, f);
		if (!r)
			break;
		n += r;
	}
	fclose(f);
	*len = n;
	return buf;
}

static const uint8_t *rd;
static uint32_t ru32(void) { uint32_t v; memcpy(&v, rd, 4); rd += 4; return v; }
static uint8_t ru8(void) { return *rd++; }
static int32_t ri32(void) { int32_t v; memcpy(&v, rd, 4); rd += 4; return v; }
static int64_t ri64(void) { int64_t v; memcpy(&v, rd, 8); rd += 8; return v; }
static float rf32(void) { float v; memcpy(&v, rd, 4); rd += 4; return v; }

void bio_model_load(const char *path)
{
	size_t len, left;
	uint8_t *data = read_all(path, &len);
	int i, k;

	rd = data;
	left = len;
	if (len < 16 || memcmp(data, "ECAP", 4))
		bio_die("%s: не файл модели ecapa.bin", path);
	rd = data + 4;
	if (ru32() != 1)
		bio_die("%s: неизвестная версия файла", path);
	M.n_nodes = (int)ru32();
	M.n_tensors = (int)ru32();
	if (M.n_nodes <= 0 || M.n_nodes > 100000 || M.n_tensors <= 0 || M.n_tensors > 100000)
		bio_die("%s: неверный заголовок", path);
	M.nodes = xmalloc((size_t)M.n_nodes * sizeof *M.nodes);
	M.t = xmalloc((size_t)M.n_tensors * sizeof *M.t);
	M.in_id = UINT32_MAX;
	for (i = 0; i < M.n_nodes; i++) {
		struct node *n = &M.nodes[i];

		n->op = ru8();
		n->nin = ru8();
		if (n->op >= BIO_OP_COUNT || n->nin == 0 || n->nin > 16)
			bio_die("%s: неверный узел %d", path, i);
		n->in = xmalloc((size_t)n->nin * 4);
		for (k = 0; k < n->nin; k++)
			n->in[k] = ru32();
		n->n_int = ru8();
		n->iv = xmalloc((size_t)n->n_int * 8 + 8);
		for (k = 0; k < n->n_int; k++)
			n->iv[k] = ri64();
		n->n_flt = ru8();
		n->fv = xmalloc((size_t)n->n_flt * 4 + 4);
		for (k = 0; k < n->n_flt; k++)
			n->fv[k] = rf32();
		n->out = ru32();
		if (n->out >= (uint32_t)M.n_tensors)
			bio_die("%s: неверный выход узла %d", path, i);
		for (k = 0; k < n->nin; k++)
			if (n->in[k] >= (uint32_t)M.n_tensors)
				bio_die("%s: неверный вход узла %d", path, i);
	}
	for (i = 0; i < M.n_tensors; i++) {
		struct tensor *t = &M.t[i];

		t->kind = ru8();
		t->ndim = ri32();
		if (t->ndim < 0 || t->ndim > MAXDIM)
			bio_die("%s: неверная размерность тензора %d", path, i);
		t->size = 1;
		for (k = 0; k < t->ndim; k++) {
			t->shape[k] = ri32();
			if (t->shape[k] <= 0)
				bio_die("%s: неверная форма тензора %d", path, i);
			t->size *= t->shape[k];
		}
		switch (t->kind) {
		case TK_INTERP:
			break;
		case TK_F32:
			t->f = xmalloc((size_t)t->size * 4);
			memcpy(t->f, rd, (size_t)t->size * 4);
			rd += (size_t)t->size * 4;
			break;
		case TK_I64:
			rd += (size_t)t->size * 8;
			break;
		case TK_BOOL:
			t->b = xmalloc((size_t)t->size);
			memcpy(t->b, rd, (size_t)t->size);
			rd += (size_t)t->size;
			break;
		case TK_INT8:
			t->scale = xmalloc((size_t)t->shape[0] * 4);
			memcpy(t->scale, rd, (size_t)t->shape[0] * 4);
			rd += (size_t)t->shape[0] * 4;
			t->q = xmalloc((size_t)t->size);
			memcpy(t->q, rd, (size_t)t->size);
			rd += (size_t)t->size;
			break;
		default:
			bio_die("%s: неизвестный тип тензора %u (тензор %d)", path, t->kind, i);
		}
	}
	if ((size_t)(rd - data) != len)
		bio_die("%s: файл длиннее или короче, чем ожидается", path);
	free(data);
	for (i = 0; i < M.n_nodes; i++)
		for (k = 0; k < M.nodes[i].nin; k++) {
			struct tensor *t = &M.t[M.nodes[i].in[k]];

			if (t->kind == TK_INTERP) {
				t->last_use = i;
				if (M.in_id == UINT32_MAX)
					M.in_id = M.nodes[i].in[k];
			}
		}
	M.out_id = M.nodes[M.n_nodes - 1].out;
	(void)left;
	if (M.in_id == UINT32_MAX)
		bio_die("%s: не найден вход модели", path);
}

int bio_frames(void)
{
	return M.t[M.in_id].shape[1];
}

float *bio_input(void)
{
	if (!M.t[M.in_id].f)
		M.t[M.in_id].f = bio_alloc((size_t)M.t[M.in_id].size);
	return M.t[M.in_id].f;
}

const float *bio_run(int *dim, const uint8_t *golden)
{
	const int trace = getenv("BIO_TRACE") != NULL;

	bio_profile = trace;
	prof_deq = prof_kern = 0;
	int i, k;

	for (i = 0; i < M.n_nodes; i++) {
		const struct node *n = &M.nodes[i];
		struct tensor *o = &M.t[n->out];
		double t0 = trace ? bio_now() : 0.0;

		cur_node = i;
		switch (n->op) {
		case BIO_OP_CONV: op_conv(n, o); break;
		case BIO_OP_RELU: case BIO_OP_SIGMOID: case BIO_OP_TANH: case BIO_OP_SQRT:
			unary(n->op, &M.t[n->in[0]], o, 0, 0);
			break;
		case BIO_OP_CLIP: unary(BIO_OP_CLIP, &M.t[n->in[0]], o, n->fv[0], n->fv[1]); break;
		case BIO_OP_PAD: op_pad(n, o); break;
		case BIO_OP_SLICE: op_slice(n, o); break;
		case BIO_OP_ADD: case BIO_OP_MUL: case BIO_OP_SUB: case BIO_OP_DIV: case BIO_OP_POW:
			elementwise(n->op, &M.t[n->in[0]], &M.t[n->in[1]], o);
			break;
		case BIO_OP_REDUCESUM: op_reduce(n, o); break;
		case BIO_OP_CONCAT: op_concat(n, o); break;
		case BIO_OP_UNSQUEEZE: case BIO_OP_SQUEEZE: op_axes(n->op, n, o); break;
		case BIO_OP_TRANSPOSE: op_transpose(n, o); break;
		case BIO_OP_TILE: op_tile(n, o); break;
		case BIO_OP_WHERE: op_where(n, o); break;
		case BIO_OP_SOFTMAX: op_softmax(n, o); break;
		case BIO_OP_BN: op_bn(n, o); break;
		default: bio_die("операция %d не реализована", n->op);
		}
		if (trace) {
			char extra[80] = "";

			if (n->op == BIO_OP_CONV) {	/* размеры свёртки: вход → выход, ядро, кадры */
				const struct tensor *x = &M.t[n->in[0]], *w = &M.t[n->in[1]];

				snprintf(extra, sizeof extra, " [%d→%d k%d T%d: %.2f GMAC/s]", x->shape[1], w->shape[0], w->shape[2], o->shape[2],
					 (double)o->shape[1] * o->shape[2] * x->shape[1] * w->shape[2] / (bio_now() - t0) / 1e9);
			}
			if (!extra[0])
				snprintf(extra, sizeof extra, " [%ld значений]", o->size);
			fprintf(stderr, "узел %d (%s) %.1f мс%s\n", i, bio_op_name(n->op), (bio_now() - t0) * 1000, extra);
		}
		if (golden) {
			/* эталон: для каждого узла — счётчик и значения его выхода, по порядку узлов */
			int32_t cnt;
			double maxd = 0;

			memcpy(&cnt, golden, 4);
			golden += 4;
			if (cnt != o->size)
				bio_die("эталон: у узла %d (%s) %d значений, в файле %d", i, bio_op_name(n->op), (int)o->size, cnt);
			for (k = 0; k < cnt; k++) {
				float g;

				memcpy(&g, golden + (size_t)k * 4, 4);
				if (fabs((double)o->f[k] - g) > maxd)
					maxd = fabs((double)o->f[k] - g);
			}
			if (maxd > 1e-2)
				fprintf(stderr, "capsula-bio: узел %d (%s): расхождение с эталоном %.3e\n", i, bio_op_name(n->op), maxd);
			golden += (size_t)cnt * 4;
		}
		/* входы, которые больше не понадобятся, освобождаем */
		for (k = 0; k < n->nin; k++) {
			struct tensor *t = &M.t[n->in[k]];

			if (t->kind == TK_INTERP && t->last_use == i && t->f) {
				free(t->f);
				t->f = NULL;
			}
		}
	}
	*dim = (int)M.t[M.out_id].size;
	return M.t[M.out_id].f;
}

int bio_nodes(void)
{
	return M.n_nodes;
}
