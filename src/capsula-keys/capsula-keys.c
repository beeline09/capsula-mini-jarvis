// SPDX-License-Identifier: MIT
/*
 * capsula-keys — чистая копия сенсорных кнопок VK Capsula Mini для Джарвиса.
 *
 * Контроллер касаний Hynitron CSK05T имеет пять каналов; в дереве устройств порта им
 * назначены коды 114 («−»), 248 (KEY_MICMUTE — кнопка микрофона), 115 («+»), 148 (KEY_PROG1;
 * отдельной кнопки не соответствует, срабатывает вместе с кнопкой микрофона или рядом с ней),
 * 582 («Алиса»). Датчик срабатывает на подходе пальца, и соседние каналы задевают друг друга:
 * при касании «−» или «+» нередко срабатывает и 248, а
 * Джарвис читает 248 как «выключить микрофон» (пять касаний подряд — настройка Wi-Fi) —
 * микрофон выключался от обычных касаний.
 *
 * Программа забирает физическое устройство (EVIOCGRAB) и повторяет на виртуальном
 * uinput-устройстве «capsula-touch» «−», «+» и «Алису» сразу, а кнопку микрофона — только если
 * касание чистое: рядом с ним (за 0,3 с до нажатия и 0,25 с после отпускания) не было «−» или «+».
 * Тогда нажатие и отпускание отдаются Джарвису (он переключает микрофон по отпусканию).
 * Канал 148 срабатывает вместе с кнопкой микрофона, когда палец лежит с края (23:16 27.12:
 * 248 → 148 на 32 мс → отпускание при обычном нажатии), поэтому сам по себе он не признак
 * задевания — просто выбрасывается. Удержание дольше 1,5 с не передаётся (у Джарвиса это сопряжение Bluetooth).
 * Кто читал физическое устройство до захвата, больше не получает событий: Джарвис перечисляет
 * /dev/input при своём запуске, поэтому capsula-keys должен стартовать раньше него.
 *
 * -v — журнал всех каналов контроллера (с миллисекундами) в стандартный вывод ошибок.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/time.h>

/* Устойчивая часть UAPI (evdev, uinput) — своими словами, без linux-headers. */
struct input_event {
	struct timeval time;
	uint16_t type;
	uint16_t code;
	int32_t value;
};
enum { EV_SYN = 0x00, EV_KEY = 0x01, SYN_REPORT = 0x00 };
enum { KEY_VOLUMEDOWN = 114, KEY_VOLUMEUP = 115, KEY_MICMUTE = 248, KEY_STRAY = 148, KEY_VOICECOMMAND = 582 };
enum { MIC_NEAR_MS = 300, MIC_AFTER_MS = 250, MIC_LONG_MS = 1500 };

#define EVIOCGRAB ((1U << 30) | (4U << 16) | ('E' << 8) | 0x90)	/* _IOW('E', 0x90, int) */
#define UI_SET_EVBIT ((1U << 30) | (4U << 16) | ('U' << 8) | 100)	/* _IOW('U', 100, int) */
#define UI_SET_KEYBIT ((1U << 30) | (4U << 16) | ('U' << 8) | 101)
#define UI_DEV_CREATE 0x5501					/* _IO('U', 1) */
#define UI_DEV_DESTROY 0x5502					/* _IO('U', 2) */

struct uinput_user_dev {
	char name[80];
	uint16_t id[4];		/* bus, vendor, product, version */
	uint32_t ff_effects_max;
	uint32_t absmax[64];
	uint32_t absmin[64];
	uint32_t absfuzz[64];
	uint32_t absflat[64];
};

static volatile sig_atomic_t stopping;

static void on_signal(int sig)
{
	(void)sig;
	stopping = 1;
}

static void keys_log(const char *fmt, ...)
{
	va_list ap;

	fputs("capsula-keys: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static int kept(uint16_t code)
{
	return code == KEY_VOLUMEDOWN || code == KEY_VOLUMEUP || code == KEY_VOICECOMMAND;
}

static unsigned long long mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000 + (unsigned long long)ts.tv_nsec / 1000000;
}

/* Сенсорную площадку — по имени контроллера. */
static int open_source(const char *explicit_path)
{
	static const char name_of[] = "CSK05T";
	char path[64], name[128] = "";
	int i, fd;

	if (explicit_path)
		return open(explicit_path, O_RDWR);
	for (i = 0; i < 16; i++) {
		snprintf(path, sizeof path, "/dev/input/event%d", i);
		fd = open(path, O_RDWR);
		if (fd < 0)
			continue;
		memset(name, 0, sizeof name);
		if (ioctl(fd, ((2U << 30) | ((sizeof name - 1) << 16) | ('E' << 8) | 0x06) /* EVIOCGNAME */,
			  name) >= 0 && strstr(name, name_of)) {
			keys_log("источник: %s (%s)", path, name);
			return fd;
		}
		close(fd);
	}
	return -1;
}

int main(int argc, char **argv)
{
	const char *source = argc > 1 && strcmp(argv[1], "-v") ? argv[1] : NULL;
	const char *uinput_path = argc > 2 && strcmp(argv[1], "-v") ? argv[2] : "/dev/uinput";
	int verbose = argc > 1 && !strcmp(argv[1], "-v");
	struct uinput_user_dev dev;
	struct input_event ev;
	struct sigaction sa;
	ssize_t n;
	int fd, ufd, rc = 1;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	/* Сначала виртуальное устройство: не выйдет — уходим, ничего не захватывая,
	 * и Джарвис продолжает читать физическое как раньше. */
	ufd = open(uinput_path, O_WRONLY | O_NONBLOCK);
	if (ufd < 0) {
		keys_log("%s: %s", uinput_path, strerror(errno));
		return 1;
	}
	if (ioctl(ufd, UI_SET_EVBIT, (void *)EV_SYN) || ioctl(ufd, UI_SET_EVBIT, (void *)EV_KEY) ||
	    ioctl(ufd, UI_SET_KEYBIT, (void *)KEY_VOLUMEDOWN) ||
	    ioctl(ufd, UI_SET_KEYBIT, (void *)KEY_VOLUMEUP) ||
	    ioctl(ufd, UI_SET_KEYBIT, (void *)KEY_VOICECOMMAND) ||
	    ioctl(ufd, UI_SET_KEYBIT, (void *)KEY_MICMUTE)) {
		keys_log("настройка uinput: %s", strerror(errno));
		close(ufd);
		return 1;
	}
	memset(&dev, 0, sizeof dev);
	snprintf(dev.name, sizeof dev.name, "capsula-touch");
	dev.id[0] = 0x06;	/* BUS_VIRTUAL */
	dev.id[2] = 0x0001;	/* product */
	if (write(ufd, &dev, sizeof dev) != (ssize_t)sizeof dev ||
	    ioctl(ufd, UI_DEV_CREATE, NULL)) {
		keys_log("создание устройства uinput: %s", strerror(errno));
		close(ufd);
		return 1;
	}

	fd = open_source(source);
	if (fd < 0) {
		keys_log("контроллер касаний не найден");
		ioctl(ufd, UI_DEV_DESTROY, NULL);
		close(ufd);
		return 1;
	}
	if (ioctl(fd, EVIOCGRAB, (void *)1)) {
		keys_log("захват %s: %s", source ? source : "контроллера", strerror(errno));
		ioctl(ufd, UI_DEV_DESTROY, NULL);
		close(ufd);
		close(fd);
		return 1;
	}

	keys_log("работаю: 114, 115, 582 проходят сразу, кнопка микрофона 248 — только чистым касанием, прочие каналы отброшены%s", verbose ? " (журнал всех каналов)" : "");
	rc = 0;
	{
		/* Кнопка микрофона: press/release копятся и отдаются после выдержки, если рядом
		 * не оказалось «−», «+» или 148 — тогда это было задевание. */
		struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
		unsigned long long mic_press = 0, mic_release = 0, other_at = 0;
		int mic_down = 0, mic_cross = 0;

		while (!stopping) {
			int timeout = -1;

			if (!mic_down && mic_release) {
				long long left = (long long)(mic_release + MIC_AFTER_MS) - (long long)mono_ms();

				timeout = left > 0 ? (int)left : 0;
			}
			if (poll(&pfd, 1, timeout) == 0) {
				/* выдержка после отпускания прошла */
				if (mic_cross) {
					if (verbose)
						keys_log("кнопка микрофона: задели рядом с другой площадкой — не передаю");
				} else {
					struct input_event out = { .type = EV_KEY, .code = KEY_MICMUTE };

					if (verbose)
						keys_log("кнопка микрофона: чистое касание — передаю (удержание %llu мс)", mic_release - mic_press);
					out.value = 1;
					if (write(ufd, &out, sizeof out) == (ssize_t)sizeof out) {
						out.type = EV_SYN;
						out.code = SYN_REPORT;
						out.value = 0;
						write(ufd, &out, sizeof out);
					}
					out.type = EV_KEY;
					out.code = KEY_MICMUTE;
					out.value = 0;
					if (write(ufd, &out, sizeof out) == (ssize_t)sizeof out) {
						out.type = EV_SYN;
						out.code = SYN_REPORT;
						write(ufd, &out, sizeof out);
					}
				}
				mic_release = 0;
				mic_cross = 0;
				continue;
			}
			n = poll(&pfd, 1, 0) >= 0 ? read(fd, &ev, sizeof ev) : -1;
			if (n != (ssize_t)sizeof ev) {
				if (n < 0 && (errno == EINTR || errno == EAGAIN))
					continue;
				keys_log("чтение: %s", n < 0 ? strerror(errno) : "обрыв");
				rc = 1;
				break;
			}
			if (ev.type == EV_KEY) {
				unsigned long long now = mono_ms();

				if (verbose)
					keys_log("[%llu мс] код %u значение %d", now, ev.code, ev.value);
				if (ev.code == KEY_MICMUTE) {
					if (ev.value == 1) {
						mic_down = 1;
						mic_press = now;
						/* незадолго до этого касались «−» или «+» — палец соскользнул */
						mic_cross = other_at && now - other_at <= MIC_NEAR_MS;
					} else if (ev.value == 0 && mic_down) {
						mic_down = 0;
						mic_release = now;
						if (now - mic_press > MIC_LONG_MS)
							mic_cross = 1;	/* удержание — у Джарвиса сопряжение Bluetooth, не передаём */
					}
					continue;
				}
				if (ev.code == KEY_STRAY)
					continue;	/* 148 — край кнопки микрофона или промежуток; сам не признак задевания */
				if ((mic_down || mic_release) && (ev.code == KEY_VOLUMEDOWN || ev.code == KEY_VOLUMEUP))
					mic_cross = 1;
				if (ev.value)
					other_at = now;
			}
			if (ev.type == EV_KEY && !kept(ev.code))
				continue;	/* прочие каналы молча выбрасываем */
			if (ev.type == EV_KEY || (ev.type == EV_SYN && ev.code == SYN_REPORT)) {
				memset(&ev.time, 0, sizeof ev.time);	/* время поставит ядро */
				if (write(ufd, &ev, sizeof ev) != (ssize_t)sizeof ev) {
					keys_log("запись в uinput: %s", strerror(errno));
					rc = 1;
					break;
				}
			}
		}
	}

	ioctl(fd, EVIOCGRAB, (void *)0);
	ioctl(ufd, UI_DEV_DESTROY, NULL);
	close(fd);
	close(ufd);
	return rc;
}
