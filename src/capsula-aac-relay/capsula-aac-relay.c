// SPDX-License-Identifier: MIT
/*
 * capsula-aac-relay — локальный перекодировщик интернет-радио для колонки.
 *
 * Плагин «Радио» Джарвиса декодирует AAC только частично (symphonia: AAC-LC без SBR/PS
 * и только кадры ADTS без CRC), поэтому потоки AAC+ (HE-AAC, *.aacp) у него молчат.
 * Эта программа тянет такой поток, декодирует его библиотекой fdk-aac, кодирует в MP3
 * (lame) и отдаёт по HTTP на localhost — плагин слушает уже обычный MP3.
 *
 *   capsula-aac-relay -s 127.0.0.1:8123=https://stream.example/radio.aacp [-b 128] [-n "Имя"]
 *
 * Один процесс держит сколько угодно потоков (по -s на каждый), по потоку на приём
 * соединения. На каждого клиента заводится свой забор источника (curl), кодировщик
 * начинается с чистого листа; клиент ушёл — забор прекращается.
 *
 * Сборка (Alpine, musl): gcc -O2 -o capsula-aac-relay capsula-aac-relay.c -lfdk-aac -lmp3lame -lpthread
 * На колонке: apk add fdk-aac lame-libs
 */

#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <fdk-aac/aacdecoder_lib.h>
#include <lame/lame.h>

#define PCM_CAP 8192		/* сэмплов: 2048 на канал при SBR × 2 канала, с запасом */
#define IN_CAP 65536
#define UPSTREAM_IDLE_S 20	/* столько секунд без данных от станции — сброс клиента */
#define MAX_BAD 60		/* столько подряд нераскодированных кадров — поток испорчен */

static volatile sig_atomic_t stopping;
static struct stream *streams_all[8];	/* чтобы остановить своих curl по SIGTERM */
static int streams_n;

/* -------------------------------------------------------------------- журнал */

static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;

static void logf_(const char *stream, const char *fmt, ...)
{
	char buf[512], ts[16];
	time_t t = time(NULL);
	va_list ap;
	int n;

	strftime(ts, sizeof ts, "%H:%M:%S", localtime(&t));
	n = snprintf(buf, sizeof buf, "aac-relay: %s [%s] ", ts, stream);
	va_start(ap, fmt);
	if (n > 0 && (size_t)n < sizeof buf)
		n += vsnprintf(buf + n, sizeof buf - (size_t)n, fmt, ap);
	va_end(ap);
	if (n > 0 && (size_t)n < sizeof buf - 1)
		buf[n++] = '\n';
	pthread_mutex_lock(&log_mu);
	if (n > 0)
		fwrite(buf, 1, (size_t)n, stderr);	/* одна запись — строки потоков не переплетаются */
	pthread_mutex_unlock(&log_mu);
}

/* ---------------------------------------------------------------------- поток */

struct stream {
	char name[48], bind[64], url[1024];
	int port, bitrate;
	pthread_t tid;
	volatile pid_t child;		/* curl этого потока сейчас (0 — нет) */
	int allow_file;			/* источник — файл (только для проверки: -s порт=файл) */
};

/* Остановка службы: своим curl — SIGTERM и уйти, не дожидаясь потоков. */
static void on_stop(int sig)
{
	int i;

	(void)sig;
	signal(SIGTERM, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	for (i = 0; i < streams_n; i++)
		if (streams_all[i] && streams_all[i]->child > 0)
			kill(streams_all[i]->child, SIGTERM);
	_exit(0);
}

/* Источник потока: curl для http(s), открытый файл — для проверки без сети. */
struct source {
	pid_t pid;
	int fd;
};

static void source_close(struct source *src)
{
	if (src->fd >= 0)
		close(src->fd);
	if (src->pid > 0) {
		kill(src->pid, SIGTERM);
		waitpid(src->pid, NULL, 0);
	}
	src->fd = -1;
	src->pid = 0;
}

/* Ждёт данные не дольше timeout мс; 1 — есть, 0 — тишина, -1 — конец или ошибка. */
static int source_wait(int fd, int timeout_ms)
{
	fd_set set;
	struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };

	FD_ZERO(&set);
	FD_SET(fd, &set);
	return select(fd + 1, &set, NULL, NULL, &tv);
}

/* ------------------------------------------------------------- кадр ADTS */

/* 1 — заголовок разобран; 0 — мало данных; -1 — это не начало кадра. */
static int adts_header(const unsigned char *h, size_t avail, size_t *hdr, size_t *frame)
{
	size_t len;

	if (avail < 7)
		return 0;
	if (h[0] != 0xff || (h[1] & 0xf6) != 0xf0)
		return -1;
	len = ((size_t)(h[3] & 3) << 11) | (size_t)h[4] << 3 | (h[5] >> 5);
	*hdr = (h[1] & 1) ? 7 : 9;		/* protection_absent: с CRC заголовок 9 байт */
	if (len < *hdr || len > 8192)
		return -1;
	*frame = len;
	return 1;
}

/* ------------------------------------------------------------- кодировщик */

struct encoder {
	lame_global_flags *lame;
	int rate, channels;
	unsigned char mp3[16384];
};

static int encoder_start(struct encoder *e, int rate, int channels, int bitrate)
{
	memset(e, 0, sizeof *e);
	e->lame = lame_init();
	if (!e->lame)
		return -1;
	lame_set_in_samplerate(e->lame, rate);
	lame_set_num_channels(e->lame, channels);
	lame_set_brate(e->lame, bitrate);
	lame_set_quality(e->lame, 7);	/* качество 7: заметно быстрее, для радио достаточно */
	e->rate = rate;
	e->channels = channels;
	return lame_init_params(e->lame) < 0 ? -1 : 0;
}

/* Возвращает число байт MP3 (0 — кодировщик копит). */
static int encoder_feed(struct encoder *e, const INT_PCM *pcm, int frames)
{
	if (e->channels == 1)
		return lame_encode_buffer(e->lame, (short *)pcm, NULL, frames, e->mp3, sizeof e->mp3);
	return lame_encode_buffer_interleaved(e->lame, (short *)pcm, frames, e->mp3, sizeof e->mp3);
}

static void encoder_stop(struct encoder *e)
{
	if (e->lame)
		lame_close(e->lame);
	e->lame = NULL;
}

/* ------------------------------------------------------------------ клиент */

static int write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

/* Прочитать запрос клиента до пустой строки; первую строку — в first (адрес потока). */
static void client_request(int fd, char *first, size_t size)
{
	char buf[4096];
	size_t used = 0, n;
	ssize_t r;

	first[0] = '\0';
	while (used < sizeof buf - 1) {
		if (source_wait(fd, 2000) != 1)
			break;
		r = read(fd, buf + used, 1);
		if (r <= 0)
			break;
		used += (size_t)r;
		if (used >= 4 && !memcmp(buf + used - 4, "\r\n\r\n", 4))
			break;
		if (used >= 2 && !memcmp(buf + used - 2, "\n\n", 2))
			break;
	}
	buf[used] = '\0';
	n = strcspn(buf, "\r\n");
	if (n >= size)
		n = size - 1;
	memcpy(first, buf, n);
	first[n] = '\0';
}

/* Раскодировать percent-кодирование (и «+» не трогаем: это не форма). */
static void url_decode(char *s)
{
	char *o = s;

	for (; *s; s++) {
		if (s[0] == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
			char h[3] = { s[1], s[2], 0 };

			*o++ = (char)strtol(h, NULL, 16);
			s += 2;
		} else {
			*o++ = *s;
		}
	}
	*o = '\0';
}

/* Адрес источника из строки запроса: GET /r?u=<адрес>. NULL — запрос не такой. */
static char *upstream_from_request(const char *req, char *buf, size_t size)
{
	const char *q = strchr(req, '?');
	char *u;

	if (!q || strncmp(req, "GET /r", 6))
		return NULL;
	u = strstr(q + 1, "u=");
	if (!u)
		return NULL;
	u += 2;
	{
		size_t n = strcspn(u, " &");

		if (n >= size)
			return NULL;
		memcpy(buf, u, n);
		buf[n] = '\0';
	}
	url_decode(buf);
	return buf;
}

/* ------------------------------------------------------------ источник с ICY */

/* curl с запросом метаданных; заголовки ответа — в hdrfile (нужен icy-metaint). */
static int source_open(struct source *src, const char *url, const char *hdrfile)
{
	int fds[2];

	memset(src, 0, sizeof *src);
	src->fd = -1;
	if (!strstr(url, "://")) {
		src->fd = open(url, O_RDONLY);
		return src->fd < 0 ? -1 : 0;
	}
	if (pipe(fds))
		return -1;
	src->pid = fork();
	if (src->pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return -1;
	}
	if (src->pid == 0) {
		dup2(fds[1], STDOUT_FILENO);
		close(fds[0]);
		close(fds[1]);
		execlp("curl", "curl", "-sS", "-L", "-N", "--max-time", "0", "-A", "YaJarvis-Radio/0.1",
		       "-H", "Icy-MetaData: 1", "-D", hdrfile, url, (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	src->fd = fds[0];
	return 0;
}

/* Интервал метаданных из заголовков ответа (последний icy-metaint); 0 — метаданных нет. */
static size_t upstream_metaint(const char *hdrfile)
{
	FILE *f = fopen(hdrfile, "r");
	char line[512];
	size_t metaint = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof line, f)) {
		size_t n = strlen(line);

		if (n && line[n - 1] == '\n')
			line[n - 1] = '\0';
		if (!strncasecmp(line, "icy-metaint:", 12))
			metaint = (size_t)strtoul(line + 12, NULL, 10);
	}
	fclose(f);
	return metaint > 0 && metaint < (1u << 20) ? metaint : 0;
}

/* Выход к клиенту: MP3 с вставкой блоков метаданных каждые metaint байт звука. */
struct out {
	int fd;
	size_t metaint;		/* 0 — без метаданных */
	size_t audio_left;	/* байт звука до следующего блока */
	unsigned char meta[16 * 255 + 1];
	size_t meta_len;	/* длина текущего блока метаданных (с байтом длины), 0 — ещё не было */
	int failed;
};

static int out_meta(struct out *o, const unsigned char *meta, size_t len)
{
	if (len > sizeof o->meta)
		return -1;
	memcpy(o->meta, meta, len);
	o->meta_len = len;
	return 0;
}

static int out_audio(struct out *o, const unsigned char *data, size_t len)
{
	while (len) {
		size_t n = len;

		if (o->metaint && n > o->audio_left)
			n = o->audio_left;
		if (n && write_all(o->fd, data, n))
			return o->failed = 1;
		data += n;
		len -= n;
		if (!o->metaint)
			continue;
		o->audio_left -= n;
		if (!o->audio_left) {	/* блок метаданных: длина в единицах по 16 байт */
			unsigned char empty = 0;

			o->audio_left = o->metaint;
			if (write_all(o->fd, o->meta_len ? o->meta : &empty, o->meta_len ? o->meta_len : 1))
				return o->failed = 1;
		}
	}
	return 0;
}

/* Вход от источника: звук без метаданных — в буфер кадров. */
struct icy {
	size_t metaint;		/* 0 — метаданных нет */
	size_t audio_left;	/* байт звука до блока метаданных */
	size_t meta_left;	/* сколько байт метаданных ещё прочитать */
	size_t meta_len;	/* прочитано байт текущего блока (0 — блока нет/готов) */
	int meta_pending;	/* следующий байт — длина блока метаданных */
	unsigned char meta[16 * 255 + 1];
};

static int icy_init(struct icy *ic, size_t metaint)
{
	memset(ic, 0, sizeof *ic);
	ic->metaint = metaint;
	ic->audio_left = metaint;
	return 0;
}

/* Переносит из [src, src+*len) всё, что влезает в кадровые байты (*used — сколько скопировано). */
static int icy_feed(struct icy *ic, const unsigned char *src, size_t *len, unsigned char *dst, size_t cap,
		     size_t *used)
{
	size_t pos = 0;

	*used = 0;
	while (pos < *len) {
		size_t n;

		if (ic->meta_left) {		/* читаем блок метаданных */
			n = *len - pos;
			if (n > ic->meta_left)
				n = ic->meta_left;
			if (ic->meta_len + n <= sizeof ic->meta)
				memcpy(ic->meta + ic->meta_len, src + pos, n);
			ic->meta_len += n;
			ic->meta_left -= n;
			pos += n;
			continue;
		}
		if (ic->meta_pending) {		/* первый байт блока: длина */
			ic->meta_left = (size_t)src[pos] * 16;
			ic->meta[0] = src[pos];
			ic->meta_len = 1;
			ic->meta_pending = 0;
			pos++;
			continue;
		}
		n = *len - pos;		/* не больше, чем прочитано от станции… */
		if (n > cap - *used)
			n = cap - *used;	/* …чем место в буфере кадров… */
		if (ic->metaint && n > ic->audio_left)
			n = ic->audio_left;	/* …и чем до блока метаданных */
		if (!n)
			break;
		memcpy(dst + *used, src + pos, n);
		*used += n;
		pos += n;
		if (ic->metaint) {
			ic->audio_left -= n;
			if (!ic->audio_left) {
				ic->audio_left = ic->metaint;
				ic->meta_pending = 1;
			}
		}
	}
	*len = pos;
	return 0;
}

/* ------------------------------------------------------------- сеанс клиента */

#define WARMUP_FRAMES 4		/* первые кадры декодер выдаёт на «ядерной» частоте, пока включится SBR */
#define OUT_METAINT 16000	/* нашим метаданным всё равно, какой интервал был у станции */

struct session {
	struct stream *st;
	int fd;
	struct out out;
	HANDLE_AACDECODER dec;
	struct encoder *enc;
	INT_PCM *pcm;
	unsigned char *in;
	size_t len;
	int bad, warm, rate, channels;
	time_t started;
};

/* Все целые кадры в буфере: расшифровать, закодировать, отправить. 0 — продолжаем, -1 — конец. */
static int pump_frames(struct session *s)
{
	while (s->len >= 7) {
		size_t hdr, frame;
		AAC_DECODER_ERROR err;
		CStreamInfo *info;
		int r, n;

		r = adts_header(s->in, s->len, &hdr, &frame);
		if (r < 0) {		/* не начало кадра — ищем признак */
			memmove(s->in, s->in + 1, --s->len);
			continue;
		}
		if (r == 0 || frame > s->len)
			break;
		{
			UCHAR *p = s->in;
			UINT size = (UINT)frame, valid = (UINT)frame;

			aacDecoder_Fill(s->dec, &p, &size, &valid);
		}
		err = aacDecoder_DecodeFrame(s->dec, s->pcm, PCM_CAP, 0);
		memmove(s->in, s->in + frame, s->len - frame);
		s->len -= frame;
		if (err != AAC_DEC_OK) {
			if (++s->bad > MAX_BAD) {
				logf_(s->st->name, "поток не раскодируется (%#x), отключаю клиента", err);
				return -1;
			}
			continue;
		}
		s->bad = 0;
		info = aacDecoder_GetStreamInfo(s->dec);
		if (!info || info->numChannels < 1 || info->numChannels > 2 || info->sampleRate < 8000)
			continue;
		if (info->sampleRate != s->rate || info->numChannels != s->channels) {
			/* Настройка изменилась: на первых кадрах это включение SBR, позже — редкость. */
			if (s->enc->lame) {
				logf_(s->st->name, "параметры потока изменились: %d Гц вместо %d, перезапускаю кодировщик",
				      info->sampleRate, s->rate);
				encoder_stop(s->enc);
			}
			s->rate = info->sampleRate;
			s->channels = info->numChannels;
			s->warm = 0;
		}
		if (!s->enc->lame && ++s->warm < WARMUP_FRAMES)
			continue;
		if (!s->enc->lame) {
			if (encoder_start(s->enc, s->rate, s->channels, s->st->bitrate)) {
				logf_(s->st->name, "не удалось запустить кодировщик MP3");
				return -1;
			}
			logf_(s->st->name, "поток раскодирован: %d Гц, %d канал(а), %d сэмплов на кадр",
			      s->rate, s->channels, info->frameSize);
		}
		n = encoder_feed(s->enc, s->pcm, info->frameSize);
		if (n < 0) {
			logf_(s->st->name, "ошибка кодировщика MP3 (%d)", n);
			return -1;
		}
		if (n > 0 && out_audio(&s->out, s->enc->mp3, (size_t)n)) {
			logf_(s->st->name, "клиент отключился (%ld с эфира)", (long)(time(NULL) - s->started));
			return -1;
		}
	}
	return 0;
}

static int serve_client(struct stream *st, int fd)
{
	struct session s;
	struct source src;
	struct icy ic;
	unsigned char *raw = NULL;
	char req[2048], up[1024], hdrfile[64];
	const char *url;
	int fdh = -1;
	size_t rem = 0, raw_pos = 0;
	time_t last_meta = 0;

	memset(&s, 0, sizeof s);
	memset(&src, 0, sizeof src);
	src.fd = -1;
	s.st = st;
	s.fd = fd;
	s.started = time(NULL);
	s.out.fd = fd;

	client_request(fd, req, sizeof req);
	url = st->url[0] ? st->url : upstream_from_request(req, up, sizeof up);
	if (!url || (!strstr(url, "://") && !st->allow_file)) {
		const char msg[] = "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";

		write_all(fd, msg, sizeof msg - 1);
		close(fd);
		return -1;
	}
	/* Большие буферы — в куче: у потока musl стек 128 КБ. */
	raw = malloc(IN_CAP);
	s.in = malloc(IN_CAP);
	s.pcm = malloc(PCM_CAP * sizeof *s.pcm);
	s.enc = calloc(1, sizeof *s.enc);
	s.dec = aacDecoder_Open(TT_MP4_ADTS, 1);
	/* Заголовки ответа станции curl пишет во временный файл (уникальный для каждого клиента). */
	snprintf(hdrfile, sizeof hdrfile, "/tmp/aac-relay-%d-XXXXXX", (int)getpid());
	fdh = mkstemp(hdrfile);
	if (!raw || !s.in || !s.pcm || !s.enc || !s.dec || fdh < 0) {
		logf_(st->name, "не хватило памяти, декодера или временного файла");
		goto fail;
	}
	if (source_open(&src, url, hdrfile)) {
		logf_(st->name, "не удалось открыть источник %s: %s", url, strerror(errno));
		goto fail;
	}
	st->child = src.pid;
	logf_(st->name, "клиент подключился, тяну %s", url);
	/* Первый кусок от станции: по нему знаем, что источник жив, и успели прийти заголовки
	 * ответа (curl пишет их в файл раньше байт потока). */
	{
		int r = source_wait(src.fd, UPSTREAM_IDLE_S * 1000);
		int n = r > 0 ? (int)read(src.fd, raw, IN_CAP) : 0;

		if (n <= 0) {
			logf_(st->name, "источник не отвечает (%s)", url);
			{
				const char msg[] = "HTTP/1.0 503 Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";

				write_all(fd, msg, sizeof msg - 1);
			}
			goto done;
		}
		rem = (size_t)n;
		icy_init(&ic, src.pid > 0 ? upstream_metaint(hdrfile) : 0);
	}
	s.out.metaint = ic.metaint ? OUT_METAINT : 0;
	s.out.audio_left = OUT_METAINT;
	{
		char head[512];

		snprintf(head, sizeof head,
			 "HTTP/1.0 200 OK\r\nContent-Type: audio/mpeg\r\nicy-name: %s\r\nicy-br: %d\r\n%s"
			 "Cache-Control: no-store\r\nConnection: close\r\n\r\n", st->name, st->bitrate,
			 ic.metaint ? "icy-metaint: 16000\r\n" : "");
		if (write_all(fd, head, strlen(head)))
			goto done;
	}
	logf_(st->name, "поток принят%s", ic.metaint ? ", названия треков передаю" : "");

	while (!stopping) {
		int r, n;

		/* 1. Сырые байты (без метаданных) — в буфер кадров, пока есть и то и другое. */
		while (rem > 0 && s.len < IN_CAP - 8192) {
			size_t avail = rem, used;

			icy_feed(&ic, raw + raw_pos, &avail, s.in + s.len, IN_CAP - 8192 - s.len, &used);
			s.len += used;
			raw_pos += avail;
			rem -= avail;
			if (ic.meta_len && !ic.meta_left && !ic.meta_pending) {	/* блок метаданных целиком */
				if (out_meta(&s.out, ic.meta, ic.meta_len))
					logf_(st->name, "слишком длинный блок метаданных: %zu", ic.meta_len);
				if (time(NULL) - last_meta >= 10) {
					last_meta = time(NULL);
					logf_(st->name, "метаданные: %.*s", (int)ic.meta_len - 1, ic.meta + 1);
				}
				ic.meta_len = 0;
			}
			if (!avail)
				break;		/* место в буфере кадров кончилось */
		}
		/* 2. Целые кадры: расшифровать, закодировать, отправить. */
		if (pump_frames(&s))
			goto done;
		if (rem > 0)
			continue;	/* ещё не перенесли — кадры освободили место */
		/* 3. Читаем дальше. */
		r = source_wait(src.fd, UPSTREAM_IDLE_S * 1000);
		if (r <= 0) {
			logf_(st->name, r == 0 ? "станция молчит %d с" : "источник закончился", UPSTREAM_IDLE_S);
			goto done;
		}
		n = (int)read(src.fd, raw, IN_CAP);
		if (n <= 0) {
			logf_(st->name, "источник закончился (read), %ld с эфира", (long)(time(NULL) - s.started));
			goto done;
		}
		rem = (size_t)n;
		raw_pos = 0;
	}
done:
fail:
	st->child = 0;
	if (fdh >= 0)
		close(fdh);
	unlink(hdrfile);
	encoder_stop(s.enc);
	free(s.enc);
	free(s.pcm);
	free(s.in);
	free(raw);
	aacDecoder_Close(s.dec);
	source_close(&src);
	close(fd);
	return 0;
}

/* ------------------------------------------------------------------ служба */

static void *stream_thread(void *arg)
{
	struct stream *st = arg;
	struct sockaddr_in sa;
	int on = 1, lfd;

	memset(&sa, 0, sizeof sa);
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)st->port);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0 || setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) ||
	    bind(lfd, (struct sockaddr *)&sa, sizeof sa) || listen(lfd, 2)) {
		logf_(st->name, "не удалось слушать 127.0.0.1:%d: %s", st->port, strerror(errno));
		return NULL;
	}
	logf_(st->name, "жду клиента на 127.0.0.1:%d", st->port);
	while (!stopping) {
		int fd = accept(lfd, NULL, NULL);

		if (fd < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
		serve_client(st, fd);
	}
	close(lfd);
	return NULL;
}

static void usage(const char *me)
{
	fprintf(stderr, "использование:\n"
		"  %s -p ПОРТ [-b 128]            источник берётся из запроса: http://127.0.0.1:ПОРТ/r?u=<адрес станции>\n"
		"  %s -s 127.0.0.1:ПОРТ=URL […]   проверка без сети: источник задан заранее, можно файл\n", me, me);
}

int main(int argc, char **argv)
{
	struct stream streams[8];
	int n = 0, bitrate = 160, i, opt;
	const char *name = "";
	struct sigaction sa;
	pthread_attr_t attr;

	memset(streams, 0, sizeof streams);
	while ((opt = getopt(argc, argv, "p:s:b:n:h")) != -1) {
		char *eq, *colon;
		struct stream *st;

		if (n == 8) {
			fprintf(stderr, "больше восьми потоков не нужно\n");
			return 2;
		}
		st = &streams[n];
		switch (opt) {
		case 'p':
			st->port = atoi(optarg);
			st->url[0] = '\0';
			snprintf(st->name, sizeof st->name, "%d", st->port);
			n++;
			break;
		case 's':
			snprintf(st->url, sizeof st->url, "%s", optarg);
			eq = strchr(st->url, '=');
			if (!eq) {
				usage(argv[0]);
				return 2;
			}
			*eq = '\0';
			colon = strrchr(st->url, ':');
			if (!colon) {
				usage(argv[0]);
				return 2;
			}
			st->port = atoi(colon + 1);
			*colon = '\0';
			if (strcmp(st->url, "127.0.0.1") && strcmp(st->url, "localhost")) {
				usage(argv[0]);
				return 2;
			}
			memmove(st->url, eq + 1, strlen(eq + 1) + 1);
			st->allow_file = 1;
			n++;
			break;
		case 'b':
			bitrate = atoi(optarg);
			break;
		case 'n':
			name = optarg;
			break;
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 2;
		}
	}
	if (!n) {
		usage(argv[0]);
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_stop;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	streams_n = n;
	/* Стек больше мусловских 128 КБ: декодер и кодировщик любят стек. Большие буферы — в куче. */
	if (pthread_attr_init(&attr) || pthread_attr_setstacksize(&attr, 1024 * 1024))
		pthread_attr_init(&attr);
	for (i = 0; i < n; i++) {
		streams[i].bitrate = bitrate;
		streams_all[i] = &streams[i];
		if (*name)
			snprintf(streams[i].name, sizeof streams[i].name, "%s", name);
		if (pthread_create(&streams[i].tid, &attr, stream_thread, &streams[i])) {
			logf_(streams[i].name, "не удалось запустить поток");
			return 1;
		}
	}
	for (i = 0; i < n; i++)
		pthread_join(streams[i].tid, NULL);
	return 0;
}
