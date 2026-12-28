// SPDX-License-Identifier: MIT
/* capsula-bio — общий заголовок: модель ECAPA в чистом C (bio_model.c) и интерфейс (capsula-bio.c). */

#include <stdint.h>

#define BIO_OP(X) X(CONV) X(RELU) X(PAD) X(SLICE) X(ADD) X(MUL) X(SUB) X(DIV) X(POW) X(REDUCESUM) \
	X(CONCAT) X(UNSQUEEZE) X(SQUEEZE) X(TRANSPOSE) X(SIGMOID) X(TANH) X(CLIP) X(SQRT) X(TILE) \
	X(WHERE) X(SOFTMAX) X(BN)
#define BIO_ENUM(n) BIO_OP_##n,
enum { BIO_OP(BIO_ENUM) BIO_OP_COUNT };
#undef BIO_ENUM

extern int bio_threads;

void bio_die(const char *fmt, ...);
double bio_now(void);
void bio_pool_start(int n);
void bio_run_parallel(void (*fn)(int index, int total, void *arg), void *arg, int total);
float *bio_alloc(size_t n);

void bio_model_load(const char *path);
int bio_frames(void);
float *bio_input(void);		/* [FRAMES][80], заполняет вызывающий */
/* Прогон модели; возвращает вектор голоса (до следующего вызова). golden — эталонные значения
 * всех промежуточных тензоров подряд (для проверки), NULL — без проверки. */
const float *bio_run(int *dim, const uint8_t *golden);
const char *bio_op_name(int op);
extern int bio_nodes(void);		/* число узлов модели */
