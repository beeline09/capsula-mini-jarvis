// SPDX-License-Identifier: MIT
/*
 * capsula-bio — распознавание говорящего для Джарвиса на колонке без прошивки Яндекс Станции.
 *
 * Штатный jarvis-bio Джарвиса рассчитан на нейросетевую библиотеку и модели голосов из прошивки
 * Станции (libtflite.so, /system/vendor/quasar/bio_lingware). На VK Capsula Mini их нет, поэтому
 * добавление голоса в панели всегда отвечало «Не удалось разобрать голос». Эта программа делает
 * то же самое открытой моделью: ECAPA-TDNN из SpeechBrain (Apache-2.0, обучена на VoxCeleb),
 * вектор голоса из 192 чисел по 2 секунды речи. Модель — ecapa.bin рядом с бинарником
 * (экспорт export_ecapa.py на Mac), исполнение — bio_model.c, без внешних библиотек.
 *
 * Признаки — ровно как в SpeechBrain (Fbank + InputNormalization): окно Хэмминга 25 мс, шаг 10 мс,
 * БПФ 400 (здесь — прямой расчёт 201 гармоники методом Гёрцеля), треугольные мел-фильтры HTK без
 * нормировки, 10·log10 с полом 1e-10 и отсечкой −80 дБ от максимума фразы, вычитание среднего
 * по фразе. Записи длиннее 2 с обрезаются посередине, короче — «закольцовываются».
 *
 * Интерфейс совместим с jarvis-bio:
 *   --bio        stdin [u32_le n][s16le 16 кГц mono] или просто s16le →
 *                {"ok":true,"emb":[...],"age":0,"gender":0,"frames":N}
 *   --ca         контрактивация не поддерживается: {"ok":false}
 *   --selftest   проверка модели: {"ok":true,...}
 *   --thresholds шкала сходства для ядра Джарвиса, чтобы оно не мерило голос штатными 66…100 %:
 *                {"guest":0.30,"confidence":0.50,"name_wait_ms":1800}
 * Дополнительно: --fbank (признаки фразы из stdin как float32), --test GOLDEN (сверка с эталоном),
 * --threads N, --model ПУТЬ (иначе ecapa.bin рядом с бинарником).
 */

#define _GNU_SOURCE

#include <libgen.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "capsula-bio.h"

#define SR 16000
#define N_FFT 400
#define HOP 160
#define WIN 400
#define BINS (N_FFT / 2 + 1)
#define N_MELS 80
#define FRAMES 200			/* длина, под которую экспортирована модель */
#define CROP (FRAMES * HOP)		/* 32000 отсчётов = 2 с */
#define NFR (FRAMES + 1)			/* кадров STFT у 2 с с центрированием */
#define TOP_DB 80.0f

static float window[WIN];
static float filt[N_MELS][BINS];
static double cosw[BINS];

/* --------------------------------------------------------------- признаки */

static void fbank_init(void)
{
	double mels[N_MELS + 2], hz[N_MELS + 2], fmin = 0.0, fmax = SR / 2.0;
	double mlo = 2595.0 * log10(1.0 + fmin / 700.0), mhi = 2595.0 * log10(1.0 + fmax / 700.0);
	int n, m, b;

	for (n = 0; n < WIN; n++)
		window[n] = (float)(0.54 - 0.46 * cos(2.0 * M_PI * n / WIN));	/* периодическое окно Хэмминга */
	for (n = 0; n < N_MELS + 2; n++)
		mels[n] = mlo + (mhi - mlo) * n / (N_MELS + 1);
	for (n = 0; n < N_MELS + 2; n++)
		hz[n] = 700.0 * (pow(10.0, mels[n] / 2595.0) - 1.0);
	for (m = 0; m < N_MELS; m++) {
		double fc = hz[m + 1], band = hz[m + 1] - hz[m];

		for (b = 0; b < BINS; b++) {
			double slope = (b * (double)SR / N_FFT - fc) / band;
			double v = slope + 1.0 < -slope + 1.0 ? slope + 1.0 : -slope + 1.0;

			filt[m][b] = (float)(v > 0 ? v : 0);
		}
	}
	for (b = 0; b < BINS; b++)
		cosw[b] = 2.0 * cos(2.0 * M_PI * b / N_FFT);
}

struct stft_arg {
	const float *x;			/* [CROP] */
	double *power;			/* [NFR][BINS] */
};

/* Мощность гармоник каждого кадра: метод Гёрцеля (состояние — double, чтобы не терять точность). */
static void stft_frames(int index, int total, void *arg)
{
	struct stft_arg *a = arg;
	int per = (NFR + total - 1) / total;
	int t0 = index * per, t1 = t0 + per < NFR ? t0 + per : NFR, t, b, n;

	for (t = t0; t < t1; t++) {
		double frame[WIN];
		int start = t * HOP - WIN / 2;		/* center=True: кадр центрирован на t·hop */

		for (n = 0; n < WIN; n++)
			frame[n] = start + n >= 0 && start + n < CROP ? (double)a->x[start + n] * window[n] : 0.0;
		for (b = 0; b < BINS; b++) {
			double c = cosw[b], s1 = 0, s2 = 0;

			for (n = 0; n < WIN; n++) {
				double s = frame[n] + c * s1 - s2;

				s2 = s1;
				s1 = s;
			}
			a->power[(long)t * BINS + b] = s1 * s1 + s2 * s2 - c * s1 * s2;
		}
	}
}

/* pcm — отсчёты [-1, 1], n штук; результат — bio_input() [FRAMES][N_MELS]. */
static void compute_fbank(const float *pcm, long n)
{
	static float crop[CROP];
	static double *power;
	float feat[NFR][N_MELS];
	float mx = -1e30f, mean;
	struct stft_arg a;
	long i;
	int t, m, b;

	if (!power)
		power = calloc((size_t)NFR * BINS, sizeof *power);
	if (!power)
		bio_die("не хватило памяти");
	/* до 2 с: обрезаем посередине или закольцовываем */
	for (i = 0; i < CROP; i++) {
		long src = n >= CROP ? (n - CROP) / 2 + i : i % n;

		crop[i] = pcm[src];
	}
	a.x = crop;
	a.power = power;
	bio_run_parallel(stft_frames, &a, bio_threads);
	for (t = 0; t < NFR; t++) {
		const double *p = power + (long)t * BINS;

		for (m = 0; m < N_MELS; m++) {
			double v = 0;

			for (b = 0; b < BINS; b++)
				v += p[b] * filt[m][b];
			feat[t][m] = 10.0f * log10f(v < 1e-10 ? 1e-10f : (float)v);
			if (feat[t][m] > mx)
				mx = feat[t][m];
		}
	}
	/* в модель идут первые FRAMES кадров; отсечка −80 дБ и среднее — по ним же */
	{
		float *in = bio_input();

		for (m = 0; m < N_MELS; m++) {
			mean = 0;
			for (t = 0; t < FRAMES; t++) {
				float v = feat[t][m] < mx - TOP_DB ? mx - TOP_DB : feat[t][m];

				in[t * N_MELS + m] = v;
				mean += v;
			}
			mean /= FRAMES;
			for (t = 0; t < FRAMES; t++)
				in[t * N_MELS + m] -= mean;
		}
	}
}

/* --------------------------------------------------------------- ввод-вывод */

static uint8_t *read_stdin(size_t *len)
{
	size_t cap = 1 << 16, n = 0;
	uint8_t *buf = malloc(cap);

	if (!buf)
		bio_die("не хватило памяти");
	for (;;) {
		size_t r;

		if (n == cap) {
			uint8_t *nb = realloc(buf, cap *= 2);

			if (!nb)
				bio_die("не хватило памяти");
			buf = nb;
		}
		r = fread(buf + n, 1, cap - n, stdin);
		if (!r)
			break;
		n += r;
	}
	*len = n;
	return buf;
}

/* Джарвис передаёт [u32 n][s16 n]; старые вызовы — просто s16. */
static float *pcm_from_stdin(long *n)
{
	size_t len;
	uint8_t *b = read_stdin(&len);
	const int16_t *s;
	long count, i;
	float *pcm;
	uint32_t hdr = 0;

	if (len >= 4)
		memcpy(&hdr, b, 4);
	if (len >= 4 && hdr > 0 && (size_t)hdr * 2 + 4 <= len && (size_t)hdr * 2 + 4 >= len - 3) {
		s = (const int16_t *)(b + 4);
		count = hdr;
	} else {
		s = (const int16_t *)b;
		count = (long)(len / 2);
	}
	pcm = malloc((size_t)(count > 0 ? count : 1) * sizeof *pcm);
	if (!pcm)
		bio_die("не хватило памяти");
	for (i = 0; i < count; i++)
		pcm[i] = s[i] / 32768.0f;
	free(b);
	*n = count;
	return pcm;
}

/* --------------------------------------------------------- где в записи речь */

static int cmp_float(const void *a, const void *b)
{
	float x = *(const float *)a, y = *(const float *)b;

	return x < y ? -1 : x > y;
}

static void *xmalloc(size_t n)
{
	void *p = malloc(n ? n : 1);

	if (!p)
		bio_die("не хватило памяти");
	return p;
}

/* Кадры по 10 мс (шаг STFT); кадр «с голосом», если его энергия выше порога. Когда в записи
 * есть тишина или шум (разброс уровней больше 35 дБ), порог — пик минус 30 дБ, но не ниже
 * десятый процентиль плюс 12 дБ: шум ниже речи речью не считается. Сплошная речь — пик минус
 * 35 дБ. Возвращает число кадров. */
static long voiced_mask(const float *pcm, long n, uint8_t *v)
{
	long nf = n / HOP, f, i;
	float *db, *sorted, peak = -1e30f, p10, thr;
	double s;

	if (nf <= 0)
		return 0;
	db = xmalloc((size_t)nf * sizeof *db);
	sorted = xmalloc((size_t)nf * sizeof *sorted);
	for (f = 0; f < nf; f++) {
		s = 0;
		for (i = 0; i < HOP; i++)
			s += (double)pcm[f * HOP + i] * pcm[f * HOP + i];
		db[f] = 10.0f * log10f((float)(s / HOP) + 1e-12f);
		if (db[f] > peak)
			peak = db[f];
	}
	memcpy(sorted, db, (size_t)nf * sizeof *db);
	qsort(sorted, (size_t)nf, sizeof *sorted, cmp_float);
	p10 = sorted[nf / 10];
	/* в записи есть тишина или шум (разброс больше 35 дБ) — режем по шуму; сплошная речь —
	 * только по пику, чтобы не потерять тихие звуки */
	if (peak - p10 > 35.0f)
		thr = peak - 30.0f > p10 + 12.0f ? peak - 30.0f : p10 + 12.0f;
	else
		thr = peak - 35.0f;
	for (f = 0; f < nf; f++)
		v[f] = db[f] > thr;
	free(db);
	free(sorted);
	return nf;
}

/* Вектор голоса записи. Джарвис передаёт либо образец (запись с начала речи, 2,5–4 с), либо буфер
 * слова активации: последние ~3 с микрофона, где «Джарвис» — в самом конце, а перед ним может быть
 * тишина, телевизор или чужой разговор. Подсказку даёт переменная JARVIS_BIO_MODE: "wake" — буфер
 * слова активации, иначе — образец.
 * Из записи берутся только кадры с голосом (в буфере слова — из последних 2,5 с): молчание и чужая
 * речь размывают вектор. Буфер слова — последние 2 с речи, короче — закольцовываются, один вектор.
 * Образец — окна по 2 с подряд (последнее короче, если остаток не меньше секунды): каждое окно —
 * отдельный вектор ("embs"), "emb" — их среднее; в записи проверки речь бывает только в начале,
 * поэтому окна раскладываются по всей записи, а не по её концу.
 * Если речи нет совсем — как раньше: среднее окон всей записи (такой вектор ни с кем не сходится). */
#define TAIL (SR * 5 / 2)			/* последние 2,5 с буфера слова */
#define LONG (SR * 6)				/* сколько записи разбирать в режиме образца */
static long speech_ms;			/* сколько речи нашлось в записи — для диагностики */
static float embs[6][1024];		/* векторы окон образца */
static int n_embs;

static const float *embed(const float *pcm, long n, int *dim, int wake)
{
	static float sum[1024];
	static float *speech;
	static uint8_t *voiced;
	const float *e;
	long nfr, f, i, off, tail, ns = 0, take, count = 0, start, cap = wake ? TAIL : LONG;
	int any = 0;

	if (!speech) {
		speech = xmalloc((size_t)cap * 4);
		voiced = xmalloc(cap / HOP + 1);
	}
	tail = n > cap ? cap : n;
	off = wake ? n - tail : 0;
	nfr = voiced_mask(pcm + off, tail, voiced);
	for (f = 0; f < nfr; f++)
		any |= voiced[f];
	if (any) {
		for (f = 0; f < nfr; f++) {
			/* ±10 мс по краям, чтобы не резать согласные и переходы */
			if (!voiced[f] && !(f > 0 && voiced[f - 1]) && !(f + 1 < nfr && voiced[f + 1]))
				continue;
			for (i = 0; i < HOP && ns < cap; i++)
				speech[ns++] = pcm[off + f * HOP + i];
		}
		speech_ms = ns * 1000 / SR;
		if (wake || ns < CROP * 9 / 10) {
			/* короткий кусок (слово активации): последние 2 с речи, короче — закольцованные */
			take = ns > CROP ? CROP : ns;
			if (ns > CROP)
				memmove(speech, speech + ns - CROP, (size_t)CROP * 4);
			compute_fbank(speech, take);
			return bio_run(dim, NULL);
		}
		/* образец: окна по 2 с подряд и последнее окно с концом записи */
		memset(sum, 0, sizeof sum);
		n_embs = 0;
		for (start = 0; ns - start >= SR && n_embs < 6; start += CROP) {
			compute_fbank(speech + start, ns - start > CROP ? CROP : ns - start);
			e = bio_run(dim, NULL);
			if (*dim > 1024)
				bio_die("вектор голоса длиннее 1024");
			memcpy(embs[n_embs], e, (size_t)*dim * 4);
			for (i = 0; i < *dim; i++)
				sum[i] += e[i];
			n_embs++;
			if (ns - start <= CROP)
				break;
		}
		count = n_embs;
		for (i = 0; i < *dim; i++)
			sum[i] /= (float)count;
		return sum;
	}
	speech_ms = 0;
	memset(sum, 0, sizeof sum);
	{
		long step = SR / 2, last = tail > CROP ? tail - CROP : 0;

		for (start = 0; start <= last && count < 6; start += step) {
			e = pcm + off + (start > last ? last : start);
			compute_fbank(e, tail - (e - pcm - off));
			e = bio_run(dim, NULL);
			if (*dim > 1024)
				bio_die("вектор голоса длиннее 1024");
			for (i = 0; i < *dim; i++)
				sum[i] += e[i];
			count++;
		}
	}
	for (i = 0; i < *dim; i++)
		sum[i] /= (float)count;
	return sum;
}

static void print_vector(const float *v, int dim)
{
	int i;

	for (i = 0; i < dim; i++)
		printf("%s%.6g", i ? "," : "", (double)v[i]);
}

static void print_emb(const float *emb, int dim, long frames)
{
	int k;

	printf("{\"ok\":true,\"emb\":[");
	print_vector(emb, dim);
	printf("],\"age\":0.0000,\"gender\":0.0000,\"frames\":%ld,\"speech_ms\":%ld", frames, speech_ms);
	if (n_embs > 0) {
		printf(",\"embs\":[");
		for (k = 0; k < n_embs; k++) {
			printf("%s[", k ? "," : "");
			print_vector(embs[k], dim);
			printf("]");
		}
		printf("]");
	}
	printf(",\"engine\":\"ecapa-tdnn\"}\n");
}

/* Диагностика: если рядом с моделью есть каталог bio-dump — каждая запись сохраняется туда
 * как <время в мс>.s16 (сырые отсчёты), чтобы разбирать, почему голос узнался или нет;
 * при меньше 20 МБ свободных не пишет. */
static void dump_recording(const float *pcm, long n, const char *model)
{
	char *exe = strdup(model), *dir = dirname(exe), path[4096];
	struct stat st;
	struct statvfs vfs;
	struct timespec ts;
	FILE *f;
	long i;

	if (!dir || snprintf(path, sizeof path, "%s/bio-dump", dir) >= (int)sizeof path || stat(path, &st) || !S_ISDIR(st.st_mode)) {
		free(exe);
		return;
	}
	free(exe);
	if (statvfs(path, &vfs) || (long long)vfs.f_bavail * vfs.f_bsize < 20L * 1024 * 1024)
		return;				/* меньше 20 МБ свободных — флешку не заполняем */
	clock_gettime(CLOCK_REALTIME, &ts);
	snprintf(path + strlen(path), sizeof path - strlen(path), "/%lld%03ld.s16", (long long)ts.tv_sec, ts.tv_nsec / 1000000);
	f = fopen(path, "wb");
	if (!f)
		return;
	for (i = 0; i < n; i++) {
		float v = pcm[i] * 32768.0f;
		int16_t s = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;

		fwrite(&s, 2, 1, f);
	}
	fclose(f);
}

static double norm_of(const float *v, int n)
{
	double s = 0;
	int i;

	for (i = 0; i < n; i++)
		s += (double)v[i] * v[i];
	return sqrt(s);
}

static void selftest(void)
{
	float *in = bio_input();
	long i;
	int dim, total = (int)bio_frames() * N_MELS;
	const float *emb;
	double t0;

	/* небольшой шумовой сигнал — чтобы проверить, что все операции выполняются */
	for (i = 0; i < total; i++)
		in[i] = (float)((unsigned)((i * 1103515245u + 12345u) >> 16) % 2000u - 1000u) / 1000.0;
	t0 = bio_now();
	emb = bio_run(&dim, NULL);
	printf("{\"ok\":true,\"engine\":\"ecapa-tdnn\",\"dim\":%d,\"frames\":%d,\"threads\":%d,\"ms\":%.0f,\"norm\":%.2f}\n",
	       dim, bio_frames(), bio_threads, (bio_now() - t0) * 1000, norm_of(emb, dim));
}

/* Эталон (export_ecapa.py): для каждого промежуточного тензора файла — счётчик и значения;
 * первые n_nodes записей — выходы узлов по порядку, последняя — вход модели. */
static uint8_t *golden_load(const char *path, int n_nodes, const float **features, int *features_n)
{
	FILE *f = fopen(path, "rb");
	uint8_t *data;
	long len;
	int i;
	int32_t cnt = 0;
	uint8_t *p;

	if (!f)
		bio_die("не открыть эталон %s", path);
	fseek(f, 0, SEEK_END);
	len = ftell(f);
	fseek(f, 0, SEEK_SET);
	data = malloc((size_t)len);
	if (!data || fread(data, 1, (size_t)len, f) != (size_t)len)
		bio_die("не прочитать эталон %s", path);
	fclose(f);
	p = data;
	for (i = 0; i < n_nodes; i++) {
		memcpy(&cnt, p, 4);
		if (cnt < 0)
			bio_die("эталон: неверный счётчик");
		p += 4 + (size_t)cnt * 4;
	}
	memcpy(&cnt, p, 4);
	*features = (const float *)(p + 4);
	*features_n = cnt;
	return data;
}

int main(int argc, char **argv)
{
	const char *model = getenv("CAPSULA_BIO_MODEL"), *golden_path = NULL;
	int mode_ca = 0, mode_self = 0, mode_fbank = 0, mode_test = 0, i, dim;
	long n;
	float *pcm;
	const float *emb;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--bio"))
			;		/* режим по умолчанию */
		else if (!strcmp(argv[i], "--thresholds")) {
			/* Косинусное сходство этой модели: тот же голос на микрофоне колонки — 0.35–0.55,
			 * чужой — до 0.25; анализ окна 2 с занимает около 1.3 с, поэтому имя готово позже
			 * штатных 450 мс. Модель не нужна — ответ сразу. */
			puts("{\"guest\":0.30,\"confidence\":0.50,\"name_wait_ms\":1800}");
			return 0;
		} else if (!strcmp(argv[i], "--ca"))
			mode_ca = 1;
		else if (!strcmp(argv[i], "--selftest"))
			mode_self = 1;
		else if (!strcmp(argv[i], "--fbank"))
			mode_fbank = 1;
		else if (!strcmp(argv[i], "--test") && i + 1 < argc)
			golden_path = argv[++i], mode_test = 1;
		else if (!strcmp(argv[i], "--threads") && i + 1 < argc)
			bio_threads = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--model") && i + 1 < argc)
			model = argv[++i];
		else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			fputs("использование: capsula-bio [--bio] [--ca] [--selftest] [--thresholds] [--fbank] [--test эталон] [--threads N] [--model файл]\n", stderr);
			return 0;
		} else {
			fprintf(stderr, "capsula-bio: неизвестный аргумент %s\n", argv[i]);
			return 2;
		}
	}
	if (!model) {
		char *exe = strdup(argv[0]), *dir = dirname(exe);
		size_t need = strlen(dir) + 12;

		model = malloc(need);
		if (!model)
			bio_die("не хватило памяти");
		snprintf((char *)model, need, "%s/ecapa.bin", dir);
	}
	if (mode_ca) {
		puts("{\"ok\":false}");
		return 0;
	}
	{
		long cores = sysconf(_SC_NPROCESSORS_ONLN);

		if (bio_threads <= 0)
			bio_threads = cores > 0 && cores < 4 ? (int)cores : 3;
	}
	if (bio_threads < 1)
		bio_threads = 1;
	bio_pool_start(bio_threads);
	bio_model_load(model);
	fbank_init();
	if (mode_test) {
		const float *features;
		int features_n;
		uint8_t *golden = golden_load(golden_path, bio_nodes(), &features, &features_n);
		const float *emb;
		double t0;

		if (features_n != bio_frames() * N_MELS)
			bio_die("эталон: вход из %d значений, а модель ждёт %d", features_n, bio_frames() * N_MELS);
		memcpy(bio_input(), features, (size_t)features_n * 4);
		t0 = bio_now();
		emb = bio_run(&dim, golden);
		printf("{\"ok\":true,\"dim\":%d,\"ms\":%.0f,\"norm\":%.2f}\n", dim, (bio_now() - t0) * 1000, norm_of(emb, dim));
		free(golden);
		return 0;
	}
	if (mode_self) {
		selftest();
		return 0;
	}
	/* --bio или --fbank: читаем звук */
	pcm = pcm_from_stdin(&n);
	if (n < 8000) {
		printf("{\"ok\":false,\"error\":\"короткая запись\",\"samples\":%ld}\n", n);
		return 0;
	}
	if (mode_fbank) {
		compute_fbank(pcm, n);
		fwrite(bio_input(), 4, (size_t)(bio_frames() * N_MELS), stdout);
		return 0;
	}
	dump_recording(pcm, n, model);
	emb = embed(pcm, n, &dim, getenv("JARVIS_BIO_MODE") && !strcmp(getenv("JARVIS_BIO_MODE"), "wake"));
	print_emb(emb, dim, n);
	return 0;
}
