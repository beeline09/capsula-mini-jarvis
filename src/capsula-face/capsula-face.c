// SPDX-License-Identifier: MIT
/*
 * capsula-face — нативный плагин YaJarvis (kind "rust", api 2) для VK Capsula Mini
 * на Alpine-порте (Amlogic A113X).
 *
 * Светодиодное кольцо (12 WS2812B на /dev/spidev0.0) и четырёхразрядный дисплей
 * (seg-led-class) показывают, что делает Джарвис:
 *
 *   покой      часы (яркость — по датчику света, без него — по времени суток), кольцо темно
 *   слушает    кольцо вспыхивает зелёным и сжимается, дальше зелёная дуга медленно ползёт
 *   думает     зелёная дуга бежит по кругу
 *   отвечает   синее кольцо дышит (в темноте — тускло-красное)
 *   плеер      смена трека, запуск и пауза — синие дуги, громкость — дуга по уровню
 *   кнопки     громкость — числом и дугой; касание «Алисы» — подмигиванием
 *
 * Анимации кольца — штатные из прошивки Маруси (usr/share/voice-agent/led, файлы JSON),
 * переведённые в таблицы tools/led2c.py (stock_anim.[ch]). Кодирование кадра WS2812
 * взято из ringled.c автора порта (таблица 88 8c c8 cc, 3.34 МГц, слова по 64 бита, GRB).
 *
 * Протокол 2 с ядром: кадр = u32le длина + JSON; у каждого кадра есть "id". Запросы
 * приходят с обеих сторон, ответ — {"id":…,"result":…} или {"id":…,"error":"…"}.
 * Джарвис присылает события диалога методом "event"; плагин раз в 300 мс спрашивает
 * music.spectrum — что играет (playing, title, source) — и по изменениям играет реакции.
 * На время ответа Джарвис сам ставит музыку плагинов на паузу и возобновляет её:
 * такие паузы кольцо не показывает. stdout занят протоколом, диагностика — в stderr.
 *
 * Стенд без железа: CAPSULA_FACE_SYS (корень sysfs), CAPSULA_FACE_SPI (файл вместо
 * spidev — кадры дописываются в него), CAPSULA_FACE_INPUT, CAPSULA_FACE_AMIXER.
 * Джарвис запускает плагин с пустым окружением, поэтому в работе они не заданы.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "stock_anim.h"

#define LEDS 12
#define RESET_BYTES 128
#define FRAME_MAX (4u << 20)
#define AMIXER "/usr/bin/amixer"
#define FRAME_MS 16			/* 60 кадров в секунду, как в штатных анимациях */
#define VOLUME_POLL_MS 1000		/* как часто перечитывать громкость (не кнопкой она меняется без событий) */
#define POLL_MS 300			/* как часто спрашивать ядро, что играет */
#define NIGHT_LIGHT 0.35		/* ниже — темная комната: ночные варианты анимаций */
#define DARK_MIN 0.6			/* доля яркости кольца в полной темноте */

_Static_assert(LEDS == STOCK_LEDS, "кольцо и штатные анимации должны совпадать по числу светодиодов");
enum { A_NONE = -1 };		/* реакции кольца нет */

/* Устойчивая часть UAPI ядра (evdev и spidev) — своими словами, чтобы сборка не зависела
 * от linux-headers; раскладка и числа совпадают с linux/input.h и linux/spi/spidev.h. */
struct input_event {
	struct timeval time;
	uint16_t type;
	uint16_t code;
	int32_t value;
};
enum { EV_KEY = 0x01, KEY_VOLUMEDOWN = 114, KEY_VOLUMEUP = 115, KEY_PROG1 = 148, KEY_MICMUTE = 248, KEY_VOICECOMMAND = 582 };
#define EVIOCGNAME(len) ((2U << 30) | ((len) << 16) | ('E' << 8) | 0x06)

struct spi_ioc_transfer {
	uint64_t tx_buf, rx_buf;
	uint32_t len, speed_hz;
	uint16_t delay_usecs;
	uint8_t bits_per_word, cs_change, tx_nbits, rx_nbits;
	uint16_t pad;
};
#define SPI_IOC_MESSAGE_1 0x40206b00u	/* _IOW('k', 0, struct spi_ioc_transfer[1]) */

static volatile sig_atomic_t stopping;

/* ------------------------------------------------------------------ мелочи */

static unsigned long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000 + (unsigned long long)ts.tv_nsec / 1000000;
}

static void nap_ms(unsigned ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };

	nanosleep(&ts, NULL);
}

static void cf_log(const char *fmt, ...)
{
	va_list ap;

	fputs("capsula-face: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static double clampd(double v, double lo, double hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static int clampi(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/* ------------------------------------------------------------------- файлы */

/* Пути для стенда без железа. */
static const char *sys_root = "";
static const char *spi_path = "/dev/spidev0.0";
static int spi_is_file;		/* стенд: CAPSULA_FACE_SPI указывает на файл, а не на spidev */
static const char *input_path;
static const char *amixer = AMIXER " -c 0 sget Master";
static int not_capsula;		/* чужая колонка: на init отвечаем ошибкой и выходим */

static int sys_write(const char *path, const void *buf, size_t len)
{
	static const char *warned;
	ssize_t n;
	int fd, err;

	/* Как перенаправление «>» в clockdisp: для sysfs усечение безразлично,
	 * а обычный файл стенда не копит старые цифры за новыми. */
	fd = open(path, O_WRONLY | O_TRUNC);
	if (fd < 0)
		goto fail;
	n = write(fd, buf, len);
	err = n == (ssize_t)len ? 0 : errno ? errno : EIO;
	close(fd);
	if (!err)
		return 0;
	errno = err;
fail:
	err = errno;
	if (warned != path) {
		cf_log("%s: %s", path, strerror(err));
		warned = path;
	}
	return -1;
}

static int sys_fmt(const char *path, const char *fmt, ...)
{
	char buf[96];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= sizeof buf)
		return -1;
	return sys_write(path, buf, (size_t)n);
}

static ssize_t sys_read_all(const char *path, void *buf, size_t len)
{
	ssize_t n;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, len);
	close(fd);
	return n;
}

/* Небольшой файл целиком, без хвостовых пробелов и переводов строки; NULL — не удалось. */
static char *sys_line(const char *path, char *buf, size_t size)
{
	ssize_t n = sys_read_all(path, buf, size - 1);

	if (n < 0)
		return NULL;
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' ' || buf[n - 1] == '\r'))
		n--;
	buf[n] = '\0';
	return buf;
}

/* ------------------------------------------------------------------- поиск */

static char d_message[400], d_map[400], d_bright[400], d_lux[400];
static char colon[2][400], colon_trig[2][400];
static int have_display, have_bright, have_colon, have_lux;

static void discover(void)
{
	glob_t g;
	char pat[400];
	size_t i;

	snprintf(pat, sizeof pat, "%s/sys/bus/platform/devices/*/linedisp.*/message", sys_root);
	if (!glob(pat, 0, NULL, &g) && g.gl_pathc > 0) {
		char *slash;

		snprintf(d_message, sizeof d_message, "%s", g.gl_pathv[0]);
		slash = strrchr(d_message, '/');
		*slash = '\0';
		snprintf(d_map, sizeof d_map, "%s/map_seg7", d_message);
		snprintf(pat, sizeof pat, "%s/../brightness", d_message);
		if (access(pat, W_OK))
			snprintf(pat, sizeof pat, "%s/device/brightness", d_message);
		if (!access(pat, W_OK)) {
			snprintf(d_bright, sizeof d_bright, "%s", pat);
			have_bright = 1;
		}
		*slash = '/';
		have_display = 1;
		cf_log("дисплей: %s", d_message);
	} else {
		cf_log("дисплей не найден, остаётся кольцо");
	}
	globfree(&g);

	for (i = 0; i < 2; i++) {
		snprintf(colon[i], sizeof colon[i], "%s/sys/class/leds/clock:colon:%s/brightness",
			 sys_root, i ? "bottom" : "top");
		snprintf(colon_trig[i], sizeof colon_trig[i], "%s/sys/class/leds/clock:colon:%s/trigger",
			 sys_root, i ? "bottom" : "top");
	}
	have_colon = !access(colon[0], W_OK);

	snprintf(pat, sizeof pat, "%s/sys/bus/iio/devices/iio:device*/name", sys_root);
	if (!glob(pat, 0, NULL, &g)) {
		char name[64];

		for (i = 0; i < g.gl_pathc && !have_lux; i++) {
			if (sys_line(g.gl_pathv[i], name, sizeof name) && !strncmp(name, "bh1730", 6)) {
				size_t n = (size_t)(strrchr(g.gl_pathv[i], '/') - g.gl_pathv[i]);

				snprintf(d_lux, sizeof d_lux, "%.*s/in_illuminance_input", (int)n, g.gl_pathv[i]);
				have_lux = 1;
			}
		}
	}
	globfree(&g);
	cf_log("датчик света: %s", have_lux ? d_lux : "нет, яркость по часам");
}

/* ----------------------------------------------------------------- дисплей */

static int disp_bright = 255;		/* текущая скважность ШИМ, её же получают точки двоеточия */
static int colon_state[2] = { -1, -1 };

static void disp_set_bright(int v)
{
	v = clampi(v, 0, 255);
	if (v == disp_bright)
		return;
	disp_bright = v;
	colon_state[0] = colon_state[1] = -1;	/* двоеточие следует за дисплеем */
	if (have_bright)
		sys_fmt(d_bright, "%d", v);
}

static void disp_colon(int top, int bottom)
{
	int v[2] = { top ? disp_bright : 0, bottom ? disp_bright : 0 };
	int i;

	if (!have_colon)
		return;
	for (i = 0; i < 2; i++)
		if (v[i] != colon_state[i]) {
			sys_fmt(colon[i], "%d", v[i]);
			colon_state[i] = v[i];
		}
}

static int disp_text(const char *text)
{
	if (!have_display)
		return -1;
	return sys_write(d_message, text, 4);
}

/* Четыре произвольные сегментные маски: как в clockdisp, они вписываются в четыре
 * служебных кода таблицы map_seg7 (вся таблица возвращается одним записом). */
static int disp_masks(unsigned a, unsigned b, unsigned c, unsigned d)
{
	static const char codes[4] = { 1, 2, 3, 4 };
	uint8_t table[128];
	ssize_t n;

	if (!have_display)
		return -1;
	n = sys_read_all(d_map, table, sizeof table);
	if (n != (ssize_t)sizeof table) {
		cf_log("%s: читается %zd байт, нужно %zu — дисплей отключён", d_map, n, sizeof table);
		have_display = 0;
		return -1;
	}
	table[1] = (uint8_t)a;
	table[2] = (uint8_t)b;
	table[3] = (uint8_t)c;
	table[4] = (uint8_t)d;
	if (sys_write(d_map, table, sizeof table))
		return -1;
	return disp_text(codes);
}

/* Глаза — на средней паре разрядов, «нос» — нижняя точка двоеточия (маски из clockdisp). */
#define EYE_ARCH 0x23		/* a b f — открытый глаз */
#define EYE_LINE 0x40		/* g     — прищур */
#define EYE_ROUND 0x5c		/* c d e f g — маленький и круглый */
#define EYE_WIDE 0x3f		/* всё   — широко открытый */

/* ------------------------------------------------------------------ кольцо */

struct rgb {
	uint8_t r, g, b;
};

/* Два бита данных — один байт SPI: значения фирменного драйвера (см. ringled.c). */
static const uint8_t sym[4] = { 0x88, 0x8c, 0xc8, 0xcc };

static uint8_t *enc_byte(uint8_t *dst, unsigned v)
{
	*dst++ = sym[(v >> 6) & 3];
	*dst++ = sym[(v >> 4) & 3];
	*dst++ = sym[(v >> 2) & 3];
	*dst++ = sym[v & 3];
	return dst;
}

static int ring_send(const struct rgb *pix, unsigned bright)
{
	static uint8_t tx[4096], rx[4096];
	struct spi_ioc_transfer xf;
	size_t len = 0, off;
	unsigned i;
	int fd;

	/* Захват, данные, захват: ведущая серия гарантирует начало кадра, ведомая показывает его. */
	for (i = 0; i < RESET_BYTES; i++)
		tx[len++] = 0;
	for (i = 0; i < LEDS; i++) {
		/* Микросхема принимает зелёный, красный, синий. */
		len = (size_t)(enc_byte(tx + len, pix[i].g * bright / 100) - tx);
		len = (size_t)(enc_byte(tx + len, pix[i].r * bright / 100) - tx);
		len = (size_t)(enc_byte(tx + len, pix[i].b * bright / 100) - tx);
	}
	for (i = 0; i < RESET_BYTES; i++)
		tx[len++] = 0;

	/* DMA хочет целые 64-битные слова и не меньше 16 байт. */
	while (len % 8 || len < 16)
		tx[len++] = 0;
	for (off = 0; off < len; off += 8) {
		size_t a = 0, b = 7;

		while (a < b) {
			uint8_t t = tx[off + a];

			tx[off + a] = tx[off + b];
			tx[off + b] = t;
			a++;
			b--;
		}
	}

	/* Стенд без железа: «кольцо» — обычный файл, кадры дописываются в него. */
	if (spi_is_file) {
		ssize_t n;

		fd = open(spi_path, O_WRONLY | O_APPEND | O_CREAT, 0644);
		if (fd < 0)
			return -1;
		n = write(fd, tx, len);
		close(fd);
		return n == (ssize_t)len ? 0 : -1;
	}

	fd = open(spi_path, O_RDWR);
	if (fd < 0)
		return -1;
	memset(&xf, 0, sizeof xf);
	xf.tx_buf = (unsigned long)tx;
	xf.rx_buf = (unsigned long)rx;	/* путь DMA отображает буферы в обе стороны */
	xf.len = (uint32_t)len;
	xf.speed_hz = 3340000;
	xf.bits_per_word = 64;
	if (ioctl(fd, SPI_IOC_MESSAGE_1, &xf) < 0) {
		int err = errno;

		close(fd);
		errno = err;
		return -1;
	}
	close(fd);
	return 0;
}

/* ---------------------------------------------------------------- состояние */

enum { M_IDLE, M_LISTEN, M_THINK, M_SPEAK };
enum { T_NONE, T_ACK, T_VOLUME, T_HELLO, T_DEMO };

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake_cv = PTHREAD_COND_INITIALIZER;

static int mode = M_IDLE;
static unsigned long long mode_at;
static int tr = T_NONE, tr_vol;		/* tr_vol: уровень громкости, состояние для T_DEMO либо номер анимации */
static unsigned long long tr_at, tr_ms;
static unsigned ring_bright = 100;	/* проценты яркости штатных цветов */
static double light_now = 1;		/* 0 — тёмная комната, 1 — светло */
static int last_volume = -1;		/* последняя прочитанная громкость (поток кнопок) */

/* Микрофон выключен кнопкой: ядро пишет «1»/«0» в <data>/mic-muted (кнопка KEY_MICMUTE или панель).
 * Пока выключен, на кольце горит красный сегмент — последний кадр штатной mic_off; при смене
 * играются mic_off / mic_on, как в Марусе. Файл читается раз в четверть секунды. */
static const char *data_dir = "/data/opt/jarvisd";
static int mic_muted, mic_known;
static unsigned long long mic_check_at;

static int mic_muted_now(void)
{
	char path[512], buf[8];

	snprintf(path, sizeof path, "%s/mic-muted", data_dir);
	return sys_read_all(path, buf, sizeof buf) > 0 && buf[0] == '1';
}

/* Настройки (plugin.json). */
static int s_clock = 1, s_keys = 1, s_night = 40, s_day = 255, s_music = 1, s_ring_offset;

/* Реакции кольца на плеер. Одиночная анимация играет сейчас; queued ждёт конца разговора. */
static int shot_anim = A_NONE;
static unsigned long long shot_at;
static int queued_anim = A_NONE;
static unsigned long long queued_at;

/* Что играет — из music.spectrum и след по изменениям. На время ответа Джарвис ставит музыку
 * плагинов на паузу и сам возобновляет её: такая пауза (mus_hidden) кольцом не показывается,
 * а решает pause_check_at — момент, когда ясно, пауза это была или возобновление. */
static int mus_known, mus_playing, mus_hidden;
static unsigned long long pause_check_at;
static char mus_title[512], mus_source[64];

static void poke(void)
{
	pthread_mutex_lock(&mu);
	pthread_cond_broadcast(&wake_cv);
	pthread_mutex_unlock(&mu);
}

static void set_mode(int m)
{
	unsigned long long now = now_ms();

	pthread_mutex_lock(&mu);
	if (mode != m) {
		mode = m;
		mode_at = now;
		if (m == M_IDLE) {
			/* Разговор окончен: очередь (не старше пяти секунд) выходит на кольцо. */
			if (queued_anim != A_NONE) {
				if (now - queued_at <= 5000) {
					shot_anim = queued_anim;
					shot_at = now;
				}
				queued_anim = A_NONE;
			}
			/* Музыку остановили ради ответа и за разговор не возобновили: может, Джарвис
			 * возобновит её только сейчас — даём полторы секунды. */
			if (mus_hidden && !mus_playing)
				pause_check_at = now + 1500;
		}
	}
	pthread_mutex_unlock(&mu);
	poke();
}

static void set_transient(int kind, unsigned ms, int vol)
{
	pthread_mutex_lock(&mu);
	tr = kind;
	tr_vol = vol;
	tr_at = now_ms();
	tr_ms = ms;
	pthread_mutex_unlock(&mu);
	poke();
}

/* Реакция на плеер: в разговоре кольцо занято — сыграть после него. */
static void anim_react(int a)
{
	pthread_mutex_lock(&mu);
	if (mode == M_IDLE) {
		shot_anim = a;
		shot_at = now_ms();
	} else {
		queued_anim = a;
		queued_at = now_ms();
	}
	pthread_mutex_unlock(&mu);
	poke();
}

/* Часть названия до тире: у радио это имя станции, у трека — автор. */
static int same_head(const char *a, const char *b)
{
	const char *da = strstr(a, " \xE2\x80\x94 "), *db = strstr(b, " \xE2\x80\x94 ");
	size_t la = da ? (size_t)(da - a) : strlen(a), lb = db ? (size_t)(db - b) : strlen(b);

	return la == lb && !strncmp(a, b, la);
}

/* Что играет — снимок ядра раз в POLL_MS. По переходам и смене названия решаем, какая реакция
 * нужна кольцу (START, PAUSE, NEXT). Пока идёт разговор, реакция ждёт его конца (anim_react). */
static unsigned long long last_react_at, mus_at;

static void music_update(int playing, const char *title, const char *source)
{
	unsigned long long now = now_ms();
	int in_dialog, react = A_NONE;

	pthread_mutex_lock(&mu);
	in_dialog = mode != M_IDLE;
	if (mus_known) {
		if (playing && !mus_playing) {
			/* Музыку ставили на паузу ради ответа — Джарвис вернул её сам, кольцо молчит. */
			if (!mus_hidden)
				react = A_START;
			mus_hidden = 0;
			pause_check_at = 0;
		} else if (!playing && mus_playing) {
			if (in_dialog) {
				mus_hidden = 1;	/* скорее всего пауза ради ответа — решит pause_check_at */
			} else {
				react = A_PAUSE;
			}
		} else if (playing && mus_playing && title[0] && mus_title[0] && strcmp(title, mus_title)) {
			int radio = !strcmp(source, "radio");

			/* У радио название меняется с каждой песней в потоке: реагируем только на смену станции. */
			if (radio != !strcmp(mus_source, "radio"))
				;	/* сменился источник — это переход playing, он и решает */
			else if (!radio || !same_head(title, mus_title))
				react = A_NEXT;
		}
		if (react != A_NONE && last_react_at && now - last_react_at < 2500)
			react = A_NONE;	/* подряд две реакции — показывает только первая */
	}
	mus_known = 1;
	mus_playing = playing;
	snprintf(mus_title, sizeof mus_title, "%s", title);
	snprintf(mus_source, sizeof mus_source, "%s", source);
	mus_at = now;
	if (mus_hidden && pause_check_at && now >= pause_check_at) {
		/* Разговор окончен, музыка так и не вернулась — это была настоящая пауза. */
		mus_hidden = 0;
		pause_check_at = 0;
		if (!playing)
			react = A_PAUSE;
	}
	pthread_mutex_unlock(&mu);

	if (react != A_NONE) {
		last_react_at = now;
		anim_react(react);
	}
}

/* ------------------------------------------------------------- изображения */

static struct rgb rgb_make(double r, double g, double b)
{
	struct rgb c;

	c.r = (uint8_t)clampd(r, 0, 255);
	c.g = (uint8_t)clampd(g, 0, 255);
	c.b = (uint8_t)clampd(b, 0, 255);
	return c;
}

static struct rgb rgb_scale(struct rgb c, double s)
{
	s = clampd(s, 0, 1);
	return rgb_make(c.r * s, c.g * s, c.b * s);
}

static void anim_put(const struct stock_anim *an, unsigned f, struct rgb *pix);

/* Длина анимации в десятых миллисекунды (считается один раз). */
static unsigned long long anim_total(int a)
{
	static unsigned long long total[A_COUNT];
	unsigned long long sum = 0;
	unsigned f;

	if (total[a])
		return total[a];
	for (f = 0; f < stock_anims[a].frames; f++)
		sum += stock_anims[a].dur[f];
	return total[a] = sum ? sum : 1;
}

/* Кадр анимации: t — время от начала (мс), level — номер кадра-уровня (для шкалы громкости).
 * Неповторяющаяся анимация после последнего кадра возвращает 0. */
static int anim_frame(int a, unsigned long long t, int level, struct rgb *pix)
{
	const struct stock_anim *an = &stock_anims[a];
	unsigned f;

	if (an->levels) {
		f = (unsigned)clampi(level, 0, (int)an->frames - 1);
	} else {
		unsigned long long t10 = t * 10, acc = 0;

		if (an->loop)
			t10 %= anim_total(a);
		for (f = 0; f < an->frames; f++) {
			acc += an->dur[f];
			if (t10 < acc)
				break;
		}
		if (f == an->frames)
			return 0;
	}
	anim_put(an, f, pix);
	return 1;
}

/* Кадр f анимации на кольцо (со сдвигом начала кольца из настроек). */
static void anim_put(const struct stock_anim *an, unsigned f, struct rgb *pix)
{
	unsigned i, k;

	pthread_mutex_lock(&mu);
	i = (unsigned)s_ring_offset % LEDS;	/* сдвиг начала кольца (настройка) */
	pthread_mutex_unlock(&mu);
	for (k = 0; k < LEDS; k++) {
		const uint8_t *c = an->px + ((size_t)f * LEDS + k) * 3;

		pix[(k + i) % LEDS] = rgb_make(c[0], c[1], c[2]);
	}
}

/* Последний кадр анимации — для состояния, которое держится (микрофон выключен). */
static int anim_frame_last(int a, struct rgb *pix)
{
	const struct stock_anim *an = &stock_anims[a];

	if (!an->frames)
		return 0;
	anim_put(an, an->frames - 1, pix);
	return 1;
}

/* Смена состояния микрофона по файлу ядра: играет штатную реакцию и запоминает. */
static void mic_update(unsigned long long now)
{
	int mm, changed;

	if (mic_known && now < mic_check_at)
		return;
	mic_check_at = now + 250;
	mm = mic_muted_now();
	pthread_mutex_lock(&mu);
	changed = mic_known && mm != mic_muted;
	mic_muted = mm;
	if (changed) {
		shot_anim = mm ? A_MIC_OFF : A_MIC_ON;
		shot_at = now;
	}
	mic_known = 1;
	pthread_mutex_unlock(&mu);
	if (changed)
		cf_log("микрофон %s: кольцо %s", mm ? "выключен" : "включён", mm ? "показывает красный сегмент" : "гасит сегмент");
}

/* Что горит на кольце сейчас: 1 — кадр в pix, 0 — темно, 2 — статичный кадр в pix (пишется на
 * кольцо один раз, пока не изменится освещение). Очерёдность: кнопки и демо, разговор, реакция на
 * плеер, индикация выключенного микрофона. light — 0 тёмная комната … 1 светло (ночью — тусклые
 * варианты и приглушение). */
static int ring_frame(struct rgb *pix, unsigned long long now, double light)
{
	unsigned long long at = mode_at;
	int m, trk, vol, a, mm, night = light < NIGHT_LIGHT;

	pthread_mutex_lock(&mu);
	m = mode;
	trk = tr;
	vol = tr_vol;
	a = shot_anim;
	mm = mic_muted;
	pthread_mutex_unlock(&mu);

	if (trk == T_VOLUME) {
		if (!anim_frame(night ? A_VOLUME_NIGHT : A_VOLUME, 0, vol, pix))
			return 0;
	} else if (trk == T_HELLO) {
		if (!anim_frame(A_READY, now - tr_at, 0, pix))
			return 0;
	} else if (trk == T_DEMO) {
		if (vol < 100) {	/* состояние разговора */
			m = vol;
			at = tr_at;
			goto dialog;
		}
		anim_frame(vol - 100, (now - tr_at) % (anim_total(vol - 100) / 10 + 1), 0, pix);	/* по кругу */
	} else if (m != M_IDLE) {
dialog:
		if (m == M_LISTEN) {
			if (!anim_frame(A_LISTEN_START, now - at, 0, pix))
				anim_frame(A_LISTEN, now - at, 0, pix);
		} else if (m == M_THINK) {
			anim_frame(A_THINK, now - at, 0, pix);
		} else {
			anim_frame(night ? A_SPEAK_NIGHT : A_SPEAK, now - at, 0, pix);
		}
	} else if (a != A_NONE) {
		if (!anim_frame(a, now - shot_at, 0, pix)) {
			pthread_mutex_lock(&mu);
			if (shot_anim == a)
				shot_anim = A_NONE;	/* сыграла */
			pthread_mutex_unlock(&mu);
			if (!mm)
				return 0;
			return anim_frame_last(A_MIC_OFF, pix) ? 2 : 0;	/* сыграла — остаётся сегмент */
		}
	} else if (mm) {
		/* микрофон выключен: красный сегмент горит, пока его не включат. Кадр статичный — 2 */
		return anim_frame_last(A_MIC_OFF, pix) ? 2 : 0;
	} else {
		return 0;
	}
	return 1;
}

/* Глаза по состоянию диалога. */
static void face_of(int m, unsigned long long t, unsigned *l, unsigned *r)
{
	switch (m) {
	case M_LISTEN:
		/* Круглые либо дугой, взгляд меняется раз в секунду; раз в 4.2 с — моргание. */
		if (t % 4200 < 120)
			*l = *r = EYE_LINE;
		else if (t % 2000 < 1000)
			*l = *r = EYE_ROUND;
		else
			*l = *r = EYE_ARCH;
		break;
	case M_THINK:
		if (t % 700 < 350) {
			*l = EYE_ROUND;
			*r = EYE_LINE;
		} else {
			*l = EYE_LINE;
			*r = EYE_ROUND;
		}
		break;
	case M_SPEAK:
		*l = *r = t % 190 < 95 ? EYE_WIDE : EYE_ROUND;
		break;
	default:
		*l = *r = EYE_ARCH;
		break;
	}
}

/* Что показывать: текст (четыре знака и двоеточие) либо лицо (глаза и нос).
 * Пишет в дисплей только то, что изменилось с прошлого кадра. */
static void display_frame(unsigned long long now)
{
	static char last_text[5];
	static unsigned last_l, last_r;
	static int last_is_text = -1;
	char text[5] = "    ";
	unsigned l = EYE_ARCH, r = EYE_ARCH;
	int nose = 0, top = 0, is_text = 0;
	unsigned long long t;
	int m, trk, vol;

	pthread_mutex_lock(&mu);
	m = mode;
	trk = tr;
	vol = tr_vol;
	pthread_mutex_unlock(&mu);
	t = now - mode_at;

	if (trk == T_VOLUME) {
		if (vol < 0)
			strcpy(text, "  --");
		else
			snprintf(text, sizeof text, "%4d", clampi(vol, 0, 999));
		is_text = 1;
	} else if (trk == T_ACK) {
		/* Касание «Алисы»: подмигивание — глаза закрываются, затем правый остаётся прищуренным.
		 * Только дисплей: кольцо на касание не зажигается. */
		if (now - tr_at < 120) {
			l = r = EYE_LINE;
		} else {
			l = EYE_ARCH;
			r = EYE_LINE;
		}
		nose = 1;
	} else if (trk == T_HELLO && now - tr_at < 140) {
		l = r = EYE_LINE;
		nose = 1;
	} else if (trk == T_DEMO && vol < 100) {
		face_of(vol, now - tr_at, &l, &r);
		nose = 1;
	} else if (trk == T_DEMO || m == M_IDLE) {
		if (s_clock) {
			/* покой: часы, без ведущего нуля часа — « 9:05» */
			time_t now_s = time(NULL);
			struct tm tm;

			localtime_r(&now_s, &tm);
			snprintf(text, sizeof text, "%2d%02d", tm.tm_hour, tm.tm_min);
			is_text = 1;
			top = nose = 1;
		} else {
			nose = 1;
		}
	} else {
		face_of(m, t, &l, &r);
		nose = 1;
	}

	if (is_text != last_is_text || (is_text ? strcmp(text, last_text) : l != last_l || r != last_r)) {
		int rc = is_text ? disp_text(text) : disp_masks(0, l, r, 0);

		if (rc) {
			last_is_text = -1;	/* не вышло — повторить в следующем кадре */
		} else {
			last_is_text = is_text;
			strcpy(last_text, text);
			last_l = l;
			last_r = r;
		}
	}
	disp_colon(top, nose);	/* сама не пишет лишнего */
}

/* ------------------------------------------------------------------ отрисовка */

/* 0 — тёмная комната, 1 — светло. По датчику bh1730 (логарифмическая шкала до 60 люкс),
 * без него — по часам: ночь с 23 до 8. Чтение датчика может занять время его интеграции,
 * поэтому оно живёт в отдельном потоке. */
static double light_level(void)
{
	char buf[64];
	double lux = -1;
	time_t now;
	struct tm tm;

	if (have_lux && sys_line(d_lux, buf, sizeof buf))
		lux = atof(buf);
	if (lux >= 0)
		return clampd(log10(lux + 1) / log10(60), 0, 1);
	time(&now);
	localtime_r(&now, &tm);
	return (tm.tm_hour >= 23 || tm.tm_hour < 8) ? 0 : 1;
}

static void *ambient_thread(void *arg)
{
	(void)arg;
	for (;;) {
		double light = light_level();

		pthread_mutex_lock(&mu);
		light_now = light;
		pthread_mutex_unlock(&mu);
		poke();
		nap_ms(2000);
	}
	return NULL;
}

/* Единственный поток, который пишет в дисплей и кольцо; до deadline (MONOTONIC, мс). */
static void render_until(unsigned long long deadline)
{
	static struct rgb pix[LEDS];
	const struct rgb dark[LEDS] = { { 0, 0, 0 } };
	unsigned long long last_light = 0, frame0 = 0;
	int ring_dark = 0, ring_ok = 1;

	while (!stopping) {
		unsigned long long now = now_ms();
		int active, trk, day, night, i;
		unsigned wait, bright;
		struct timespec ts;
		double light, scale;
		static double hold_scale = -1;	/* освещение, при котором написан статичный кадр */
		int hold;

		if (now >= deadline)
			break;

		pthread_mutex_lock(&mu);
		if (tr != T_NONE && now - tr_at >= tr_ms)
			tr = T_NONE;
		trk = tr;
		light = light_now;
		day = s_day;
		night = s_night;
		bright = ring_bright;
		pthread_mutex_unlock(&mu);

		mic_update(now);

		if (now - last_light >= 500) {
			/* Яркость дисплея: плавно, шаг к цели раз в полсекунды (порядка трёх секунд на весь путь). */
			int target = (int)(night + (day - night) * light + 0.5);

			last_light = now;
			if (disp_bright != target) {
				int d = target - disp_bright, step = abs(d) < 48 ? d : d / 2;

				if (abs(step) < 24)
					step = d > 0 ? 24 : -24;
				disp_set_bright(disp_bright + step);
			}
		}

		display_frame(now);

		active = ring_frame(pix, now, light);
		/* Штатные цвета рассчитаны на день; в темноте кольцо гасим вместе с дисплеем. */
		scale = DARK_MIN + (1 - DARK_MIN) * light;
		if (active == 2 && hold_scale >= 0 && fabs(scale - hold_scale) < 0.02) {
			active = 0;	/* статичный кадр уже на кольце, освещение то же */
			hold = 1;
		} else {
			hold = 0;
		}
		if (active) {
			for (i = 0; i < LEDS; i++)
				pix[i] = rgb_scale(pix[i], scale);
			if (ring_ok && ring_send(pix, bright)) {
				cf_log("кольцо недоступно: %s", strerror(errno));
				ring_ok = 0;
			}
			ring_dark = 0;
			hold_scale = active == 2 ? scale : -1;
		} else if (!ring_dark && !hold && ring_ok) {
			ring_send(dark, bright);
			ring_dark = 1;
			hold_scale = -1;
		}

		/* Кадр каждые 16 мс от предыдущего: время самой отрисовки не добавляется к паузе.
		 * Без кольца частота нужна только пока на дисплее что-то движется (подмигивание). */
		now = now_ms();
		if ((active == 1) || trk != T_NONE) {
			frame0 = frame0 && now < frame0 + FRAME_MS ? frame0 + FRAME_MS : now + 1;
			wait = (unsigned)(frame0 - now);
		} else {
			frame0 = 0;
			wait = 250;
		}
		pthread_mutex_lock(&mu);
		if (!stopping) {
			unsigned long long remain = deadline > now ? deadline - now : 0;

			if (wait > remain)
				wait = (unsigned)remain;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += (long)wait * 1000000L;
			if (ts.tv_nsec >= 1000000000L) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000L;
			}
			pthread_cond_timedwait(&wake_cv, &mu, &ts);
		}
		pthread_mutex_unlock(&mu);
	}
}

static void *render_thread(void *arg)
{
	(void)arg;
	render_until(ULLONG_MAX);
	return NULL;
}

/* ------------------------------------------------------------------- кнопки */

/* Сенсорные площадки: сначала чистая копия «capsula-touch» (служба capsula-keys убирает
 * каналы, которые Джарвис читает как «выключить микрофон»), иначе сам контроллер.
 * -1 — сейчас их нет. */
static int open_keys(void)
{
	static const char *const names[] = { "capsula-touch", "CSK05T" };
	glob_t g;
	char pat[400], name[128];
	size_t i;
	int k, fd = -1;

	if (input_path)
		return open(input_path, O_RDONLY);
	snprintf(pat, sizeof pat, "%s/dev/input/event*", sys_root);
	for (k = 0; k < 2 && fd < 0; k++) {
		if (glob(pat, 0, NULL, &g))
			break;
		for (i = 0; i < g.gl_pathc && fd < 0; i++) {
			int f = open(g.gl_pathv[i], O_RDONLY);

			if (f < 0)
				continue;
			memset(name, 0, sizeof name);
			if (ioctl(f, EVIOCGNAME(sizeof name - 1), name) >= 0 && strstr(name, names[k]))
				fd = f;
			else
				close(f);
		}
		globfree(&g);
	}
	return fd;
}

/* Громкость Джарвиса — это ALSA Master; шаг кнопкой он применяет через amixer. */
static int master_percent(void)
{
	FILE *f = popen(amixer, "r");
	char buf[4096], *p;
	size_t n;
	int pct = -1;

	if (!f)
		return -1;
	n = fread(buf, 1, sizeof buf - 1, f);
	buf[n] = '\0';
	pclose(f);
	/* «Mono: 35 [14%] [-92.00dB] Playback [on]» — первые скобки с процентами. */
	for (p = buf; (p = strchr(p, '[')); p++) {
		int v;

		if (sscanf(p, "[%d%%]", &v) == 1) {
			pct = v;
			break;
		}
	}
	return pct;
}

static void *keys_thread(void *arg)
{
	(void)arg;
	for (;;) {
		struct stat st;
		struct input_event ev;
		int fd, regular, keys;

		if (stopping)
			break;
		fd = open_keys();
		if (fd < 0) {
			nap_ms(2000);
			continue;
		}
		regular = !fstat(fd, &st) && S_ISREG(st.st_mode);
		for (;;) {
			struct pollfd pfd = { fd, POLLIN, 0 };
			ssize_t n;
			int pct;

			if (poll(&pfd, 1, VOLUME_POLL_MS) < 0) {
				if (stopping)
					break;
				continue;
			}
			if (!(pfd.revents & POLLIN)) {
				/* Громкость меняли не кнопкой (голосом, из панели, по Bluetooth) —
				 * кольцо отвечает той же шкалой. */
				pct = master_percent();
				if (pct >= 0 && last_volume >= 0 && abs(pct - last_volume) >= 2) {
					last_volume = pct;
					set_transient(T_VOLUME, 1800, pct);
				} else if (pct >= 0) {
					last_volume = pct;
				}
				continue;
			}
			n = read(fd, &ev, sizeof ev);
			if (n != sizeof ev)
				break;
			if (ev.type != EV_KEY)
				continue;
			/* Реагируем на отпускание, а не на касание: датчик срабатывает ещё на подходе
			 * пальца, а Джарвис меняет громкость тоже при отпускании. */
			switch (ev.code) {
			case KEY_VOLUMEUP:
			case KEY_VOLUMEDOWN:
				pthread_mutex_lock(&mu);
				keys = s_keys;
				pthread_mutex_unlock(&mu);
				if (!keys || ev.value != 0)
					break;
				/* Сначала прежний уровень, затем настоящий: Джарвис применяет шаг через
				 * ~100 мс после отпускания (при удержании — повторяет). */
				if (last_volume >= 0)
					set_transient(T_VOLUME, 1800, last_volume);
				nap_ms(260);
				pct = master_percent();
				if (pct >= 0)
					last_volume = pct;
				set_transient(T_VOLUME, 1800, last_volume);
				nap_ms(300);
				pct = master_percent();
				if (pct >= 0 && pct != last_volume) {
					last_volume = pct;
					set_transient(T_VOLUME, 1800, last_volume);
				}
				break;
			case KEY_VOICECOMMAND:
				/* Площадка «Алисы». Прочие каналы контроллера (148, 248) без дела — не реагируем. */
				if (ev.value == 0)
					set_transient(T_ACK, 700, 0);
				break;
			default:
				break;
			}
		}
		close(fd);
		nap_ms(regular ? 5000 : 1000);	/* стенд: файл с событиями прочитан до конца */
	}
	return NULL;
}

/* -------------------------------------------------------------------- JSON */

/* Первое вхождение ключа и значение после него; NULL — ключа нет. */
static const char *json_value(const char *s, const char *key)
{
	char pat[80];
	const char *p = s;
	size_t n;

	n = (size_t)snprintf(pat, sizeof pat, "\"%s\"", key);
	while ((p = strstr(p, pat))) {
		const char *q = p + n;

		while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
			q++;
		if (*q == ':') {
			q++;
			while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
				q++;
			return q;
		}
		p += n;
	}
	return NULL;
}

static int json_string(const char *s, const char *key, char *out, size_t size)
{
	const char *v = json_value(s, key);
	size_t n = 0;

	if (!v || *v != '"')
		return -1;
	for (v++; *v && *v != '"'; v++) {
		if (n + 1 < size)
			out[n++] = *v;
	}
	out[n] = '\0';
	return 0;
}

/* Номер запроса (id) верхнего уровня кадра; -1, если его нет. Вложенные id (например,
 * имя плагина в init) — строки, их пропускаем. */
static long long json_id(const char *s)
{
	const char *p = s;

	while ((p = strstr(p, "\"id\":"))) {
		long long v;
		char *end;

		p += 5;
		v = strtoll(p, &end, 10);
		if (end != p)
			return v;
	}
	return -1;
}

/* Число либо dflt, когда ключа нет или там не число. */
static double json_number(const char *s, const char *key, double dflt)
{
	const char *v = json_value(s, key);
	char *end;
	double d;

	if (!v || *v == '"')
		return dflt;
	d = strtod(v, &end);
	return end == v ? dflt : d;
}

static int json_bool(const char *s, const char *key, int dflt)
{
	const char *v = json_value(s, key);

	if (!v)
		return dflt;
	if (!strncmp(v, "true", 4))
		return 1;
	if (!strncmp(v, "false", 5))
		return 0;
	return dflt;
}

/* ------------------------------------------------------------------ ядро */

static void apply_settings(const char *json)
{
	double day = json_number(json, "bright_day", -1);
	int clock = json_bool(json, "clock", s_clock);
	int keys = json_bool(json, "keys", s_keys);
	int night = clampi((int)json_number(json, "bright_night", s_night), 0, 255);
	int ring;

	pthread_mutex_lock(&mu);
	ring = clampi((int)json_number(json, "ring", (double)ring_bright), 0, 100);
	s_clock = clock;
	s_keys = keys;
	s_night = night;
	ring_bright = (unsigned)ring;
	s_music = json_bool(json, "music", s_music);
	s_ring_offset = clampi((int)json_number(json, "ring_offset", (double)s_ring_offset), 0, LEDS - 1);
	if (day >= 0)
		s_day = clampi((int)day, 0, 255);
	pthread_mutex_unlock(&mu);
	poke();
}

static void handle_event(const char *json)
{
	char type[64];

	if (json_string(json, "type", type, sizeof type))
		return;
	if (!strcmp(type, "dialog.listening"))
		set_mode(M_LISTEN);
	else if (!strcmp(type, "dialog.thinking"))
		set_mode(M_THINK);
	else if (!strcmp(type, "dialog.speaking_start"))
		set_mode(M_SPEAK);
	else if (!strcmp(type, "dialog.speaking_end"))
		/* Дальше будет либо новое listening, либо ended: до этого — «думает». */
		set_mode(M_THINK);
	else if (!strcmp(type, "dialog.ended"))
		set_mode(M_IDLE);
}

/* Кнопки карточки плагина в панели: показать состояние несколько секунд. T_DEMO показывает
 * состояние разговора (0…3, с глазами) либо одну анимацию кольца (100 + номер). */
static const struct { const char *name; int anim; } demo_anims[] = {
	{ "next", A_NEXT }, { "prev", A_PREV }, { "start", A_START }, { "pause", A_PAUSE },
	{ "mic-on", A_MIC_ON }, { "mic-off", A_MIC_OFF }, { "ready", A_READY }, { "disco", A_DISCO },
	{ "loading", A_LOADING },
};

static int demo_value(const char *what, int *kind, int *value)
{
	unsigned i;

	*kind = T_DEMO;
	if (!strcmp(what, "listen")) {
		*value = M_LISTEN;
	} else if (!strcmp(what, "think")) {
		*value = M_THINK;
	} else if (!strcmp(what, "speak")) {
		*value = M_SPEAK;
	} else if (!strncmp(what, "volume", 6)) {
		*kind = T_VOLUME;
		*value = what[6] ? clampi(atoi(what + 6), 0, 100) : 60;
	} else if (!strcmp(what, "ack")) {
		*kind = T_ACK;
		*value = 0;
	} else if (!strcmp(what, "hello")) {
		*kind = T_HELLO;
		*value = 0;
	} else if (!strcmp(what, "idle")) {
		*kind = T_NONE;
		*value = 0;
	} else {
		for (i = 0; i < sizeof demo_anims / sizeof *demo_anims; i++)
			if (!strcmp(what, demo_anims[i].name)) {
				*value = 100 + demo_anims[i].anim;
				return 0;
			}
		return -1;
	}
	return 0;
}

static int handle_action(const char *json, char *msg, size_t size)
{
	char action[64] = "";
	int kind, value;

	if (json_string(json, "action", action, sizeof action) || demo_value(action, &kind, &value))
		return -1;
	set_transient(kind, 4000, value);
	snprintf(msg, size, "Четыре секунды показываю: %s", action);
	return 0;
}

static char *frame_buf;
static size_t frame_cap;

static ssize_t read_frame(void)
{
	uint8_t hdr[4];
	size_t len;
	char *p;

	if (fread(hdr, 1, 4, stdin) != 4)
		return -1;
	len = (size_t)hdr[0] | (size_t)hdr[1] << 8 | (size_t)hdr[2] << 16 | (size_t)hdr[3] << 24;
	if (!len || len > FRAME_MAX)
		return -1;
	if (len + 1 > frame_cap) {
		p = realloc(frame_buf, len + 1);
		if (!p)
			return -1;
		frame_buf = p;
		frame_cap = len + 1;
	}
	if (fread(frame_buf, 1, len, stdin) != len)
		return -1;
	frame_buf[len] = '\0';
	return (ssize_t)len;
}

static void write_frame(const char *json, size_t n)
{
	unsigned char hdr[4] = { (unsigned char)n, (unsigned char)(n >> 8), (unsigned char)(n >> 16), (unsigned char)(n >> 24) };

	if (fwrite(hdr, 1, 4, stdout) != 4 || fwrite(json, 1, n, stdout) != n || fflush(stdout))
		stopping = 1;
}

/* Ответ на запрос с номером id; json — содержимое "result" (NULL, "true", "{…}"). */
static void reply(long long id, const char *json)
{
	char out[512];
	int n;

	if (id < 0)
		id = 0;
	n = snprintf(out, sizeof out, "{\"id\":%lld,\"result\":%s}", id, json ? json : "null");
	if (n < 0 || (size_t)n >= sizeof out)
		n = snprintf(out, sizeof out, "{\"id\":%lld,\"result\":null}", id);
	write_frame(out, (size_t)n);
}

static void reply_error(long long id, const char *msg)
{
	char out[256];

	if (id < 0)
		id = 0;
	write_frame(out, (size_t)snprintf(out, sizeof out, "{\"id\":%lld,\"error\":\"%s\"}", id, msg));
}

/* Наши запросы к ядру нумеруются с RPC_FIRST — номера запросов ядра идут с единицы. */
#define RPC_FIRST (1ll << 30)
#define RPC_RETRY_MS 30000		/* после ошибки ядра (нет права и т. п.) */
static long long rpc_next = RPC_FIRST, rpc_pending;	/* pending: номер вопроса, на который ждём ответ */
static unsigned long long next_poll;
static int polling, rpc_warned, rpc_seen;

static void ask_spectrum(unsigned long long now)
{
	char req[96];
	int n;

	n = snprintf(req, sizeof req, "{\"id\":%lld,\"method\":\"music.spectrum\",\"params\":null}", rpc_next);
	if (n > 0 && (size_t)n < sizeof req) {
		write_frame(req, (size_t)n);
		rpc_pending = rpc_next++;
	}
	next_poll = now + POLL_MS;	/* ответа нет — следующий вопрос не раньше, чем через POLL_MS */
}

/* Ответ music.spectrum: {…, "track":{"playing":bool,"title":"…","source":"…"}}. */
static void handle_spectrum(const char *json)
{
	const char *track = json_value(json, "track");
	char title[sizeof mus_title] = "", source[sizeof mus_source] = "";
	int playing;

	/* В track те же ключи, что и в целом снимке, — ищем начиная с него. Пока ничего не играло,
	 * ядро присылает только {"playing":false}: нет названия и источника — значит, пустые. */
	if (!track)
		goto bad;
	json_string(track, "title", title, sizeof title);
	json_string(track, "source", source, sizeof source);
	playing = json_bool(track, "playing", -1);
	if (playing < 0)
		goto bad;
	if (!rpc_seen) {
		rpc_seen = 1;
		cf_log("music.spectrum: %.*s", 160, track);	/* первый ответ — для диагностики */
	}
	music_update(playing, title, source);
	return;
bad:
	if (!rpc_warned++)
		cf_log("music.spectrum: неожиданный ответ ядра");
}

static void serve(void)
{
	unsigned long long now;

	for (;;) {
		struct pollfd pfd = { STDIN_FILENO, POLLIN, 0 };
		char method[32] = "";
		long long id;
		int timeout;

		now = now_ms();
		if (polling && now >= next_poll && !rpc_pending)
			ask_spectrum(now);
		timeout = polling ? (int)clampd((double)next_poll - (double)now, 0, POLL_MS) : -1;
		if (poll(&pfd, 1, timeout) < 0) {
			if (errno == EINTR && !stopping)
				continue;
			break;
		}
		if (!(pfd.revents & POLLIN)) {
			if (pfd.revents)	/* ошибка потока: stdin закрыт */
				break;
			continue;
		}
		if (read_frame() < 0)
			break;
		id = json_id(frame_buf);
		if (!json_string(frame_buf, "method", method, sizeof method)) {
			/* Запрос ядра. */
			if (!strcmp(method, "init")) {
				if (not_capsula) {
					reply_error(id, "Плагин только для VK Capsula Mini: на этой колонке нет его дисплея и кольца");
					break;
				}
				if ((long long)json_number(frame_buf, "api", 0) != 2) {
					reply_error(id, "Unsupported plugin protocol");
					break;
				}
				apply_settings(frame_buf);
				reply(id, "{\"api\":2,\"tools\":[]}");
				/* Как в стоке после загрузки: кольцо дважды мигает и заполняется зелёным. */
				set_transient(T_HELLO, 2400, 0);
				next_poll = now_ms();
				polling = s_music;
			} else if (!strcmp(method, "shutdown")) {
				reply(id, NULL);
				break;
			} else if (!strcmp(method, "uninstall")) {
				reply(id, NULL);
			} else if (!strcmp(method, "ping")) {
				reply(id, "true");
			} else if (!strcmp(method, "configure")) {
				apply_settings(frame_buf);
				polling = s_music;
				reply(id, NULL);
			} else if (!strcmp(method, "event")) {
				handle_event(frame_buf);
				reply(id, NULL);
			} else if (!strcmp(method, "panel.action")) {
				char msg[160], out[256];

				if (handle_action(frame_buf, msg, sizeof msg)) {
					reply_error(id, "Неизвестное действие");
				} else {
					snprintf(out, sizeof out, "{\"message\":\"%s\"}", msg);
					reply(id, out);
				}
			} else {
				reply(id, NULL);
			}
			if (stopping)
				break;
		} else if (id >= 0 && rpc_pending && id == rpc_pending) {
			/* Ответ на наш вопрос. */
			rpc_pending = 0;
			if (strstr(frame_buf, "\"error\":")) {
				if (!rpc_warned++)
					cf_log("music.spectrum: %s", json_value(frame_buf, "error") ? json_value(frame_buf, "error") : "ошибка");
				next_poll = now_ms() + RPC_RETRY_MS;
			} else {
				handle_spectrum(frame_buf);
			}
		}
	}
}

/* Уйти аккуратно: кольцо потушить, на дисплее оставить часы (или пустой экран). */
static void finish(void)
{
	const struct rgb dark[LEDS] = { { 0, 0, 0 } };
	char text[5] = "    ";
	int top = 0, bottom = 0, clock;

	pthread_mutex_lock(&mu);
	clock = s_clock;
	pthread_mutex_unlock(&mu);
	stopping = 1;
	poke();
	nap_ms(60);
	ring_send(dark, 100);
	if (have_display) {
		if (clock) {
			time_t now = time(NULL);
			struct tm tm;

			localtime_r(&now, &tm);
			snprintf(text, sizeof text, "%2d%02d", tm.tm_hour, tm.tm_min);
			top = bottom = 1;
		}
		disp_text(text);
		disp_colon(top, bottom);
	}
}

/* capsula-face --demo listen|think|speak|volumeNN|ack|hello|idle [секунды] — показать без Джарвиса. */
static int demo(int argc, char **argv)
{
	const char *what = argc > 0 ? argv[0] : "hello";
	unsigned sec = argc > 1 ? (unsigned)clampi(atoi(argv[1]), 1, 600) : 4;
	int kind, value;

	if (demo_value(what, &kind, &value)) {
		fputs("capsula-face: --demo listen|think|speak|volumeNN|ack|hello|idle|next|prev|start|pause|ready|disco [секунды]\n", stderr);
		return 2;
	}

	set_transient(kind, sec * 1000, value);
	render_until(now_ms() + (unsigned long long)sec * 1000);
	finish();
	return 0;
}

static void on_signal(int sig)
{
	(void)sig;
	stopping = 1;
}

/* Колонка опознаётся по дереву устройств: model «VK Capsula Mini (Amlogic A113X)»,
 * compatible «vk,capsula-mini, amlogic,a113d, …». Чужая колонка — плагин не запускается
 * (ядро показывает ошибку из init в карточке плагина). */
static int model_is_capsula(void)
{
	static const char *paths[] = {
		"/proc/device-tree/model",
		"/proc/device-tree/compatible",
	};
	FILE *f;
	char buf[256];
	size_t n;
	unsigned i;

	for (i = 0; i < sizeof paths / sizeof paths[0]; i++) {
		f = fopen(paths[i], "rb");
		if (!f)
			continue;
		n = fread(buf, 1, sizeof buf - 1, f);
		fclose(f);
		buf[n] = 0;
		if (strstr(buf, "VK Capsula Mini") || strstr(buf, "vk,capsula-mini"))
			return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	const char *env;
	struct sigaction sa;
	pthread_t tid;
	char buf[32];
	int i;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	if ((env = getenv("CAPSULA_FACE_SYS")))
		sys_root = env;
	if ((env = getenv("CAPSULA_FACE_SPI"))) {
		spi_path = env;
		spi_is_file = 1;
	}
	if ((env = getenv("CAPSULA_FACE_INPUT")))
		input_path = env;
	if ((env = getenv("CAPSULA_FACE_AMIXER")))
		amixer = env;
	if ((env = getenv("CAPSULA_FACE_DATA")))
		data_dir = env;

	/* Плагин рисует на железе Capsula. На чужой колонке — молча отвечаем на init
	 * ошибкой (см. serve) и не трогаем устройства. Стенд (--demo, CAPSULA_FACE_SYS)
	 * проверку не проходит. */
	not_capsula = !sys_root && !spi_is_file && !model_is_capsula();

	discover();
	/* Триггеры двоеточия — себе: мигание, оставленное clockdisp, больше не мешает. */
	for (i = 0; i < 2; i++)
		if (have_colon)
			sys_fmt(colon_trig[i], "none");
	/* Дневная яркость — та, что стояла в системе. */
	if (have_bright && sys_line(d_bright, buf, sizeof buf))
		disp_bright = clampi(atoi(buf), 0, 255);
	s_day = disp_bright;

	if (argc > 1 && !strcmp(argv[1], "--demo"))
		return demo(argc - 2, argv + 2);

	pthread_create(&tid, NULL, ambient_thread, NULL);
	pthread_create(&tid, NULL, keys_thread, NULL);
	pthread_create(&tid, NULL, render_thread, NULL);
	serve();
	finish();
	return 0;
}
