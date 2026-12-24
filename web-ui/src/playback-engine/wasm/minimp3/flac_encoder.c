/*
 * FLAC encoder (RFC 9639) for 16-bit mono/stereo PCM.
 *
 * Emits a fixed-blocksize stream built from fixed predictors, stereo
 * decorrelation and partitioned Rice coding. One block holds one MPEG Layer II
 * frame, so continuous decoder output is encoded without added delay. Input of
 * any length is accepted; an incomplete block is kept for the next call.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define EXPORT
#endif

#define BLOCK_SIZE 1152
#define BLOCK_SIZE_CODE 3
#define SAMPLE_BITS 16
#define SAMPLE_BITS_CODE 4

#define MAX_FIXED_ORDER 4
#define PARTITION_ORDER 2
#define PARTITION_COUNT (1 << PARTITION_ORDER)
#define PARTITION_SIZE (BLOCK_SIZE / PARTITION_COUNT)
/* Largest parameter of the 4-bit Rice coding method (15 is the escape code) */
#define MAX_RICE_PARAMETER 14

/* Verbatim coding bounds the frame size; 32 bytes cover headers and checksums */
#define MAX_FRAME_BYTES (2 * BLOCK_SIZE * (SAMPLE_BITS + 1) / 8 + 32)

typedef enum { SUBFRAME_CONSTANT, SUBFRAME_VERBATIM, SUBFRAME_FIXED } SubframeKind;

/* One candidate channel signal (left, right, mid or side) and its cheapest coding */
typedef struct {
    int32_t samples[BLOCK_SIZE];
    uint32_t residual[BLOCK_SIZE]; /* zigzag-mapped, valid from index `order` */
    int sample_bits;
    SubframeKind kind;
    int order;
    int rice[PARTITION_COUNT];
} Subframe;

typedef struct {
    uint8_t* data;
    int length;
    uint64_t pending;
    int pending_bits;
} BitWriter;

typedef struct {
    int sample_rate;
    int channels;
    uint32_t frame_number;
    int fill; /* samples per channel waiting in the block */
    int16_t block[2 * BLOCK_SIZE];
    Subframe left, right, mid, side;
} FlacEncoder;

static uint8_t crc8_table[256];
static uint16_t crc16_table[256];

static void init_crc_tables(void) {
    for (int i = 0; i < 256; i++) {
        uint32_t crc8 = i;
        uint32_t crc16 = i << 8;
        for (int bit = 0; bit < 8; bit++) {
            crc8 = (crc8 & 0x80) ? (crc8 << 1) ^ 0x07 : crc8 << 1;
            crc16 = (crc16 & 0x8000) ? (crc16 << 1) ^ 0x8005 : crc16 << 1;
        }
        crc8_table[i] = (uint8_t)crc8;
        crc16_table[i] = (uint16_t)crc16;
    }
}

/* Append the low `count` bits of `value` (count <= 32) */
static inline void put_bits(BitWriter* w, uint32_t value, int count) {
    w->pending = (w->pending << count) | (value & (uint32_t)((1ULL << count) - 1));
    w->pending_bits += count;
    if (w->pending_bits >= 32) {
        w->pending_bits -= 32;
        uint32_t word = __builtin_bswap32((uint32_t)(w->pending >> w->pending_bits));
        memcpy(w->data + w->length, &word, sizeof(word));
        w->length += sizeof(word);
    }
}

/* Zero-pad to a byte boundary and move all pending bytes to the output */
static void flush_bits(BitWriter* w) {
    int padding = -w->pending_bits & 7;
    w->pending <<= padding;
    w->pending_bits += padding;
    while (w->pending_bits > 0) {
        w->pending_bits -= 8;
        w->data[w->length++] = (uint8_t)(w->pending >> w->pending_bits);
    }
}

static inline void put_rice(BitWriter* w, uint32_t value, int parameter) {
    uint32_t quotient = value >> parameter;
    for (; quotient >= 16; quotient -= 16) {
        put_bits(w, 0, 16);
    }
    /* quotient zeros, a one, then the remainder: at most 16 + 14 bits */
    put_bits(w, (1u << parameter) | (value & ((1u << parameter) - 1)), (int)quotient + 1 + parameter);
}

static uint32_t prediction_error(const Subframe* s) {
    const int32_t* x = s->samples;
    uint32_t sum = 0;
    for (int i = 2; i < BLOCK_SIZE; i++) {
        sum += (uint32_t)abs(x[i] - 2 * x[i - 1] + x[i - 2]);
    }
    return sum;
}

/* Choose the cheapest coding of a signal and prepare its residual */
static void analyze_subframe(Subframe* s) {
    const int32_t* x = s->samples;
    uint32_t* residual = s->residual;

    int is_constant = 1;
    for (int i = 1; i < BLOCK_SIZE; i++) {
        if (x[i] != x[0]) {
            is_constant = 0;
            break;
        }
    }
    if (is_constant) {
        s->kind = SUBFRAME_CONSTANT;
        return;
    }

    /* Successive differences of the signal are the residuals of predictors 0..4 */
    uint32_t sums[MAX_FIXED_ORDER + 1] = {0};
    for (int i = MAX_FIXED_ORDER; i < BLOCK_SIZE; i++) {
        int32_t d1 = x[i] - x[i - 1];
        int32_t p1 = x[i - 1] - x[i - 2];
        int32_t q1 = x[i - 2] - x[i - 3];
        int32_t r1 = x[i - 3] - x[i - 4];
        int32_t d2 = d1 - p1;
        int32_t p2 = p1 - q1;
        int32_t d3 = d2 - p2;
        int32_t p3 = p2 - (q1 - r1);
        sums[0] += (uint32_t)abs(x[i]);
        sums[1] += (uint32_t)abs(d1);
        sums[2] += (uint32_t)abs(d2);
        sums[3] += (uint32_t)abs(d3);
        sums[4] += (uint32_t)abs(d3 - p3);
    }
    int order = 0;
    for (int i = 1; i <= MAX_FIXED_ORDER; i++) {
        if (sums[i] < sums[order]) {
            order = i;
        }
    }
    s->order = order;

#define COMPUTE_RESIDUAL(prediction)                          \
    for (int i = order; i < BLOCK_SIZE; i++) {                \
        int32_t error = x[i] - (prediction);                  \
        residual[i] = ((uint32_t)error << 1) ^ (error >> 31); \
    }
    switch (order) {
        case 0:
            COMPUTE_RESIDUAL(0)
            break;
        case 1:
            COMPUTE_RESIDUAL(x[i - 1])
            break;
        case 2:
            COMPUTE_RESIDUAL(2 * x[i - 1] - x[i - 2])
            break;
        case 3:
            COMPUTE_RESIDUAL(3 * (x[i - 1] - x[i - 2]) + x[i - 3])
            break;
        default:
            COMPUTE_RESIDUAL(4 * (x[i - 1] + x[i - 3]) - 6 * x[i - 2] - x[i - 4])
            break;
    }
#undef COMPUTE_RESIDUAL

    /* Subframe header, warm-up samples, coding method and partition order */
    int bits = 8 + order * s->sample_bits + 6;
    for (int partition = 0; partition < PARTITION_COUNT; partition++) {
        int start = partition == 0 ? order : partition * PARTITION_SIZE;
        int end = (partition + 1) * PARTITION_SIZE;
        uint32_t sum = 0;
        for (int i = start; i < end; i++) {
            sum += residual[i];
        }
        /* The best parameter is floor(log2(mean)) or one below it */
        int high = 31 - __builtin_clz(sum / (uint32_t)(end - start) + 1);
        if (high > MAX_RICE_PARAMETER) {
            high = MAX_RICE_PARAMETER;
        }
        int low = high > 0 ? high - 1 : 0;
        uint32_t high_sum = 0;
        uint32_t low_sum = 0;
        for (int i = start; i < end; i++) {
            high_sum += residual[i] >> high;
            low_sum += residual[i] >> low;
        }
        uint32_t high_bits = high_sum + (uint32_t)(end - start) * (high + 1);
        uint32_t low_bits = low_sum + (uint32_t)(end - start) * (low + 1);
        s->rice[partition] = low_bits < high_bits ? low : high;
        bits += 4 + (int)(low_bits < high_bits ? low_bits : high_bits);
    }

    int verbatim_bits = 8 + BLOCK_SIZE * s->sample_bits;
    s->kind = bits < verbatim_bits ? SUBFRAME_FIXED : SUBFRAME_VERBATIM;
}

static void write_subframe(BitWriter* w, const Subframe* s) {
    switch (s->kind) {
        case SUBFRAME_CONSTANT:
            put_bits(w, 0, 8);
            put_bits(w, (uint32_t)s->samples[0], s->sample_bits);
            return;
        case SUBFRAME_VERBATIM:
            put_bits(w, 1 << 1, 8);
            for (int i = 0; i < BLOCK_SIZE; i++) {
                put_bits(w, (uint32_t)s->samples[i], s->sample_bits);
            }
            return;
        case SUBFRAME_FIXED:
            put_bits(w, (8 | s->order) << 1, 8);
            for (int i = 0; i < s->order; i++) {
                put_bits(w, (uint32_t)s->samples[i], s->sample_bits);
            }
            put_bits(w, 0, 2); /* Rice coding with 4-bit parameters */
            put_bits(w, PARTITION_ORDER, 4);
            for (int partition = 0; partition < PARTITION_COUNT; partition++) {
                int parameter = s->rice[partition];
                put_bits(w, (uint32_t)parameter, 4);
                int end = (partition + 1) * PARTITION_SIZE;
                for (int i = partition == 0 ? s->order : partition * PARTITION_SIZE; i < end; i++) {
                    put_rice(w, s->residual[i], parameter);
                }
            }
            return;
    }
}

/* Frame numbers use the extended UTF-8 scheme (31 bits, up to 6 bytes) */
static void write_frame_number(BitWriter* w, uint32_t value) {
    if (value < 0x80) {
        put_bits(w, value, 8);
        return;
    }
    int continuation = 1;
    while (continuation < 5 && value >> (5 * continuation + 6)) {
        continuation++;
    }
    put_bits(w, (0xff00u >> (continuation + 1)) | (value >> (6 * continuation)), 8);
    for (int i = continuation - 1; i >= 0; i--) {
        put_bits(w, 0x80 | ((value >> (6 * i)) & 0x3f), 8);
    }
}

static int sample_rate_code(int sample_rate) {
    switch (sample_rate) {
        case 16000:
            return 5;
        case 22050:
            return 6;
        case 24000:
            return 7;
        case 32000:
            return 8;
        case 44100:
            return 9;
        case 48000:
            return 10;
        default:
            return 0; /* taken from STREAMINFO */
    }
}

static int encode_block(FlacEncoder* enc, uint8_t* out) {
    const int16_t* pcm = enc->block;
    Subframe* first = &enc->left;
    Subframe* second = NULL;
    int assignment = 0;

    if (enc->channels == 1) {
        for (int i = 0; i < BLOCK_SIZE; i++) {
            enc->left.samples[i] = pcm[i];
        }
        analyze_subframe(&enc->left);
    } else {
        for (int i = 0; i < BLOCK_SIZE; i++) {
            int32_t l = pcm[2 * i];
            int32_t r = pcm[2 * i + 1];
            enc->left.samples[i] = l;
            enc->right.samples[i] = r;
            enc->mid.samples[i] = (l + r) >> 1;
            enc->side.samples[i] = l - r;
        }
        /* Compare the channel pairs by their second-order prediction error, so
         * that only the chosen pair needs the full analysis. */
        uint32_t left = prediction_error(&enc->left);
        uint32_t right = prediction_error(&enc->right);
        uint32_t mid = prediction_error(&enc->mid);
        uint32_t side = prediction_error(&enc->side);
        uint32_t best = left + right;
        assignment = 1;
        second = &enc->right;
        if (left + side < best) {
            best = left + side;
            assignment = 8;
            first = &enc->left;
            second = &enc->side;
        }
        if (side + right < best) {
            best = side + right;
            assignment = 9;
            first = &enc->side;
            second = &enc->right;
        }
        if (mid + side < best) {
            assignment = 10;
            first = &enc->mid;
            second = &enc->side;
        }
        analyze_subframe(first);
        analyze_subframe(second);
    }

    BitWriter w = {out, 0, 0, 0};
    put_bits(&w, 0xfff8, 16); /* sync code, fixed-blocksize stream */
    put_bits(&w, (uint32_t)((BLOCK_SIZE_CODE << 4) | sample_rate_code(enc->sample_rate)), 8);
    put_bits(&w, (uint32_t)((assignment << 4) | (SAMPLE_BITS_CODE << 1)), 8);
    write_frame_number(&w, enc->frame_number);
    enc->frame_number = (enc->frame_number + 1) & 0x7fffffff;

    flush_bits(&w);
    uint8_t crc8 = 0;
    for (int i = 0; i < w.length; i++) {
        crc8 = crc8_table[crc8 ^ out[i]];
    }
    put_bits(&w, crc8, 8);

    write_subframe(&w, first);
    if (second) {
        write_subframe(&w, second);
    }
    flush_bits(&w);

    uint16_t crc16 = 0;
    for (int i = 0; i < w.length; i++) {
        crc16 = (uint16_t)((crc16 << 8) ^ crc16_table[(crc16 >> 8) ^ out[i]]);
    }
    put_bits(&w, crc16, 16);
    flush_bits(&w);
    return w.length;
}

EXPORT
FlacEncoder* flac_encoder_create(int sample_rate, int channels) {
    if (channels < 1 || channels > 2) {
        return NULL;
    }
    FlacEncoder* enc = (FlacEncoder*)calloc(1, sizeof(FlacEncoder));
    if (enc) {
        init_crc_tables();
        enc->sample_rate = sample_rate;
        enc->channels = channels;
        enc->left.sample_bits = SAMPLE_BITS;
        enc->right.sample_bits = SAMPLE_BITS;
        enc->mid.sample_bits = SAMPLE_BITS;
        enc->side.sample_bits = SAMPLE_BITS + 1;
    }
    return enc;
}

EXPORT
void flac_encoder_destroy(FlacEncoder* enc) {
    free(enc);
}

EXPORT
int flac_encoder_max_frame_bytes(void) {
    return MAX_FRAME_BYTES;
}

/*
 * Encode interleaved PCM.
 *
 * Parameters:
 *   pcm             - interleaved samples, or NULL for silence
 *   samples         - samples per channel
 *   output          - receives the encoded frames back to back
 *   output_capacity - bytes available in output
 *   frame_sizes     - receives the byte size of each encoded frame
 *
 * Returns: number of encoded frames, or -1 when output could overflow (no input is consumed)
 */
EXPORT
int flac_encoder_write(FlacEncoder* enc, const int16_t* pcm, int samples, uint8_t* output, int output_capacity,
                       int* frame_sizes) {
    if (!enc || !output || !frame_sizes || samples < 0) {
        return -1;
    }
    if (((int64_t)enc->fill + samples) / BLOCK_SIZE * MAX_FRAME_BYTES > output_capacity) {
        return -1;
    }

    int frames = 0;
    int written = 0;
    while (samples > 0) {
        int take = BLOCK_SIZE - enc->fill;
        if (take > samples) {
            take = samples;
        }
        size_t bytes = (size_t)(take * enc->channels) * sizeof(int16_t);
        int16_t* target = enc->block + enc->fill * enc->channels;
        if (pcm) {
            memcpy(target, pcm, bytes);
            pcm += take * enc->channels;
        } else {
            memset(target, 0, bytes);
        }
        enc->fill += take;
        samples -= take;
        if (enc->fill == BLOCK_SIZE) {
            int size = encode_block(enc, output + written);
            frame_sizes[frames++] = size;
            written += size;
            enc->fill = 0;
        }
    }
    return frames;
}
