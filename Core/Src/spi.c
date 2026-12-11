/*
 * spi.c - ArduCAM Mini (OV2640) przez SPI + wykrywanie piany + UART
 *
 * Wymaga biblioteki TJpgDec (tjpgd.c, tjpgd.h, tjpgdcnf.h) z elm-chan.org/fsw/tjpgd
 * W tjpgdcnf.h ustaw: #define JD_FORMAT 0   (RGB888)
 *
 * Kod nie byl kompilowany ani testowany na sprzecie.
 */

#include "spi.h"
#include "tjpgd.h"
#include <stdio.h>
#include <string.h>

extern SPI_HandleTypeDef hspi1;

/* ---- Rejestry ArduChip ---- */
#define ARDUCHIP_TEST1      0x00
#define ARDUCHIP_MODE       0x02
#define CAM2LCD_MODE        0x01
#define ARDUCHIP_FIFO       0x04
#define FIFO_CLEAR_MASK     0x01
#define FIFO_RDPTR_RST_MASK 0x10
#define FIFO_WRPTR_RST_MASK 0x20
#define FIFO_START_MASK     0x02
#define ARDUCHIP_TRIG       0x41
#define CAP_DONE_MASK       0x08
#define FIFO_SIZE1          0x42
#define FIFO_SIZE2          0x43
#define FIFO_SIZE3          0x44
#define BURST_FIFO_READ     0x3C
#define ARDUCHIP_TIM        0x03
#define VSYNC_MASK          0x01

/* ---- Bufor na calosc zdjecia JPEG ---- */
#define PHOTO_BUF_SIZE  16400U

static uint8_t photo_buf[PHOTO_BUF_SIZE];

/* Same zera wysylane na MOSI podczas burst read (const => Flash). */
static const uint8_t photo_dummy[PHOTO_BUF_SIZE] = {0};

/* ---- Parametry wykrywania piany ---- */
#define IMG_W        320
#define IMG_H        240
#define ROI_X0       130      /* pionowy pasek wewnatrz szklanki */
#define ROI_X1       260
#define SMOOTH       4        /* okno usredniania wierszy */
#define EDGE_THR     15       /* minimalny skok jasnosci (0..255) */
#define LINE_THICK   2
#define STRIP_H      16       /* max wysokosc MCU */
#define TJD_POOL     8192

static uint8_t  tjd_pool[TJD_POOL] __attribute__((aligned(4)));
static uint8_t  strip[IMG_W * STRIP_H * 3];
static uint32_t row_sum[IMG_H];
static JDEC     jdec;         /* static - JDEC jest duzy, a stos maly */

typedef struct {
    const uint8_t *data;
    uint32_t size, pos;
    int pass;                 /* 0 = analiza, 1 = rysowanie + wysylka */
    int line_top, line_bot;   /* -1 = brak linii */
    int strip_top;
    UART_HandleTypeDef *huart;
} jdev_t;

/* ---- Niskopoziomowe funkcje SPI ---- */
void spi_write_reg(uint8_t addr, uint8_t val)
{
    uint8_t tx[2] = {addr | 0x80, val};
    uint8_t rx[2];
    HAL_GPIO_WritePin(SPI1_CS_GPIO_Port, SPI1_CS_Pin, GPIO_PIN_RESET);
    HAL_SPI_TransmitReceive(&hspi1, tx, rx, 2, HAL_MAX_DELAY);
    HAL_GPIO_WritePin(SPI1_CS_GPIO_Port, SPI1_CS_Pin, GPIO_PIN_SET);
}

uint8_t spi_read_reg(uint8_t addr)
{
    uint8_t tx_addr = (uint8_t)(addr & 0x7F);
    uint8_t tx_dummy = 0x00;
    uint8_t rx_addr = 0x00;
    uint8_t rx_data = 0x00;

    HAL_GPIO_WritePin(SPI1_CS_GPIO_Port, SPI1_CS_Pin, GPIO_PIN_RESET);

    /* Dwie oddzielne transakcje 1-bajtowe (jak w bibliotece ArduCAM). */
    HAL_SPI_TransmitReceive(&hspi1, &tx_addr, &rx_addr, 1, HAL_MAX_DELAY);
    HAL_SPI_TransmitReceive(&hspi1, &tx_dummy, &rx_data, 1, HAL_MAX_DELAY);

    HAL_GPIO_WritePin(SPI1_CS_GPIO_Port, SPI1_CS_Pin, GPIO_PIN_SET);
    return rx_data;
}

/* ---- Test komunikacji SPI ---- */
uint8_t arducam_spi_test(void)
{
    uint8_t before = spi_read_reg(ARDUCHIP_TEST1);
    spi_write_reg(ARDUCHIP_TEST1, 0x55);
    HAL_Delay(2);
    uint8_t after = spi_read_reg(ARDUCHIP_TEST1);

    printf("SPI TEST: before=0x%02X after=0x%02X (oczekiwane after=0x55)\r\n", before, after);

    if (after == 0x55) {
        printf("SPI TEST: OK\r\n");
        return 1;
    }
    printf("SPI TEST: BLAD\r\n");

    spi_write_reg(0x07, 0x80); HAL_Delay(100);
    spi_write_reg(0x07, 0x00); HAL_Delay(100);

    return 0;
}

/* ---- Wersja ArduChip - 0x40 dla modulu 2MP ---- */
uint8_t arducam_check_version(void)
{
    uint8_t rev = spi_read_reg(0x40);
    printf("ArduChip REV = 0x%02X (oczekiwane 0x40 dla modulu 2MP)\r\n", rev);
    return rev;
}

/* ====================================================================
 *                      WYKRYWANIE PIANY
 * ==================================================================== */

static size_t in_func(JDEC *jd, uint8_t *buff, size_t n)
{
    jdev_t *d = (jdev_t *)jd->device;
    size_t left = d->size - d->pos;
    if (n > left) n = left;
    if (buff) memcpy(buff, d->data + d->pos, n);
    d->pos += n;
    return n;
}

static void paint_row(uint8_t *row, uint8_t r, uint8_t g, uint8_t b, int w)
{
    for (int x = 0; x < w; x++) {
        row[x * 3] = r; row[x * 3 + 1] = g; row[x * 3 + 2] = b;
    }
}

static int out_func(JDEC *jd, void *bmp, JRECT *rc)
{
    jdev_t *d = (jdev_t *)jd->device;
    const uint8_t *p = (const uint8_t *)bmp;
    int w = rc->right - rc->left + 1;
    int h = rc->bottom - rc->top + 1;

    if (d->pass == 0) {
        /* przebieg 1: sumy jasnosci wierszy w ROI */
        for (int y = 0; y < h; y++) {
            uint32_t s = 0;
            for (int x = 0; x < w; x++) {
                int gx = rc->left + x;
                if (gx >= ROI_X0 && gx < ROI_X1) {
                    const uint8_t *px = p + (y * w + x) * 3;
                    s += (px[0] * 77 + px[1] * 150 + px[2] * 29) >> 8;
                }
            }
            row_sum[rc->top + y] += s;
        }
        return 1;
    }

    /* przebieg 2: zloz pasek */
    if (rc->left == 0) d->strip_top = rc->top;
    for (int y = 0; y < h; y++) {
        memcpy(&strip[((rc->top - d->strip_top + y) * IMG_W + rc->left) * 3],
               p + y * w * 3, w * 3);
    }

    /* ostatni blok w rzedzie MCU -> pasek gotowy: narysuj linie i wyslij */
    if (rc->right >= (int)jd->width - 1) {
        for (int y = 0; y < h; y++) {
            int ay = d->strip_top + y;
            uint8_t *row = &strip[y * IMG_W * 3];
            if (d->line_top >= 0 && ay >= d->line_top && ay < d->line_top + LINE_THICK)
                paint_row(row, 255, 0, 0, jd->width);   /* czerwona: gora piany */
            if (d->line_bot >= 0 && ay >= d->line_bot && ay < d->line_bot + LINE_THICK)
                paint_row(row, 0, 255, 0, jd->width);   /* zielona: dol piany */
        }
        /* upakuj wiersze, jesli szerokosc != IMG_W */
        if ((int)jd->width != IMG_W) {
            for (int y = 1; y < h; y++)
                memmove(&strip[y * jd->width * 3], &strip[y * IMG_W * 3], jd->width * 3);
        }
        HAL_UART_Transmit(d->huart, strip, (uint16_t)(jd->width * 3 * h), HAL_MAX_DELAY);
    }
    return 1;
}

/* Szuka gornej i dolnej granicy piany po jasnosci wierszy w ROI.
 * top: 0 = piana siega poza gorna krawedz kadru, -1 = brak
 * bot: -1 = brak piany */
static void find_foam(int *top, int *bot)
{
    uint16_t m[IMG_H];
    for (int y = 0; y < IMG_H; y++)
        m[y] = row_sum[y] / (ROI_X1 - ROI_X0);

    /* dol piany: najwiekszy spadek jasnosci idac w dol */
    int best = 0, yb = -1;
    for (int y = SMOOTH; y < IMG_H - SMOOTH; y++) {
        int a = 0, b = 0;
        for (int k = 1; k <= SMOOTH; k++) { a += m[y - k]; b += m[y + k]; }
        int dlt = (a - b) / SMOOTH;
        if (dlt > best) { best = dlt; yb = y; }
    }
    *bot = (best >= EDGE_THR) ? yb : -1;
    *top = -1;
    if (*bot < 0) return;

    /* gora piany: najwiekszy wzrost jasnosci nad dolna granica */
    best = 0;
    int yt = -1;
    for (int y = SMOOTH; y < *bot - SMOOTH; y++) {
        int a = 0, b = 0;
        for (int k = 1; k <= SMOOTH; k++) { a += m[y - k]; b += m[y + k]; }
        int dlt = (b - a) / SMOOTH;
        if (dlt > best) { best = dlt; yt = y; }
    }
    *top = (best >= EDGE_THR) ? yt : 0;
}

/* Zwraca 1 jesli wyslano PPM, 0 jesli dekodowanie sie nie udalo
 * (przed wyslaniem czegokolwiek na UART - wtedy mozna wyslac czysty JPEG). */
static uint8_t foam_send_annotated(UART_HandleTypeDef *huart,
                                   const uint8_t *jpg, uint32_t len)
{
    jdev_t dev = { jpg, len, 0, 0, -1, -1, 0, huart };

    /* ---- przebieg 1: analiza ---- */
    memset(row_sum, 0, sizeof(row_sum));
    JRESULT r = jd_prepare(&jdec, in_func, tjd_pool, TJD_POOL, &dev);
    printf("jd_prepare=%d\r\n", r);
    if (r != JDR_OK) return 0;
    printf("rozmiar JPEG: %ux%u\r\n", (unsigned)jdec.width, (unsigned)jdec.height);
    if (jdec.width > IMG_W || jdec.height > IMG_H) return 0;
    r = jd_decomp(&jdec, out_func, 0);
    printf("jd_decomp=%d\r\n", r);
    if (r != JDR_OK) return 0;

    find_foam(&dev.line_top, &dev.line_bot);
    printf("PIANA: gora=%d dol=%d (wiersze, 0=gora kadru, -1=brak)\r\n",
           dev.line_top, dev.line_bot);

    /* ---- przebieg 2: rysowanie + wysylka ---- */
    char hdr[24];
    int hl = snprintf(hdr, sizeof(hdr), "P6\n%u %u\n255\n",
                      (unsigned)jdec.width, (unsigned)jdec.height);
    uint32_t total = hl + (uint32_t)jdec.width * jdec.height * 3;

    dev.pos = 0;
    dev.pass = 1;
    if (jd_prepare(&jdec, in_func, tjd_pool, TJD_POOL, &dev) != JDR_OK) return 0;

    /* linia "ppm = N" mowi odbiornikowi, ile surowych bajtow ma przyjac */
    printf("CAPTURE: ppm = %lu bajtow\r\n", (unsigned long)total);
    HAL_UART_Transmit(huart, (uint8_t *)hdr, hl, HAL_MAX_DELAY);
    jd_decomp(&jdec, out_func, 0);
    return 1;
}

/* ====================================================================
 *                      PRZECHWYTYWANIE ZDJECIA
 * ==================================================================== */

uint8_t arducam_capture_photo(UART_HandleTypeDef *huart)
{
    /* 3. Wyczysc i zresetuj wskazniki FIFO. */
    spi_write_reg(ARDUCHIP_FIFO, FIFO_CLEAR_MASK);
    spi_write_reg(ARDUCHIP_FIFO, FIFO_CLEAR_MASK);
    spi_write_reg(ARDUCHIP_FIFO, FIFO_RDPTR_RST_MASK);
    spi_write_reg(ARDUCHIP_FIFO, FIFO_WRPTR_RST_MASK);

    /* upewnij sie, ze stara flaga CAP_DONE zniknela */
    for (int i = 0; i < 20 && (spi_read_reg(ARDUCHIP_TRIG) & CAP_DONE_MASK); i++) {
        spi_write_reg(ARDUCHIP_FIFO, FIFO_CLEAR_MASK);
        HAL_Delay(2);
    }

    /* 4. Start capture */
    spi_write_reg(ARDUCHIP_FIFO, FIFO_START_MASK);

    /* 5. Czekaj na CAP_DONE_MASK */
    uint32_t timeout_ms = 3000;
    uint32_t waited = 0;
    uint8_t trig = 0;

    do {
        trig = spi_read_reg(ARDUCHIP_TRIG);
        if (trig & CAP_DONE_MASK) break;
        HAL_Delay(5);
        waited += 5;
    } while (waited < timeout_ms);

    if (!(trig & CAP_DONE_MASK)) {
        printf("CAPTURE: TIMEOUT\r\n");
        return 0;
    }

    /* 6. Rozmiar FIFO - tylko informacyjnie (pierwszy odczyt odrzucamy) */
    (void)spi_read_reg(FIFO_SIZE1);
    uint32_t fifo_len = (spi_read_reg(FIFO_SIZE1)
                      | ((uint32_t)spi_read_reg(FIFO_SIZE2) << 8)
                      | ((uint32_t)(spi_read_reg(FIFO_SIZE3) & 0x7F) << 16)) & 0x7FFFFF;
    printf("CAPTURE: rozmiar FIFO (info) = %lu\r\n", (unsigned long)fifo_len);

    /* 7. Burst read po 64 B, az znajdziemy FF D9. Bez osobnego dummy byte:
     *    poczatek JPEG (FF D8) szukamy w pierwszych 16 bajtach. */
    uint8_t cmd = BURST_FIFO_READ;
    uint32_t n = 0, start = 0, scan = 0, len = 0;
    uint8_t have_start = 0;

    HAL_GPIO_WritePin(SPI1_CS_GPIO_Port, SPI1_CS_Pin, GPIO_PIN_RESET);
    HAL_SPI_Transmit(&hspi1, &cmd, 1, HAL_MAX_DELAY);
    while (len == 0 && n + 64 <= PHOTO_BUF_SIZE) {
        HAL_SPI_TransmitReceive(&hspi1, (uint8_t *)photo_dummy, &photo_buf[n], 64, HAL_MAX_DELAY);
        n += 64;

        if (!have_start) {
            for (uint32_t i = 0; i + 1 < n && i < 16; i++) {
                if (photo_buf[i] == 0xFF && photo_buf[i + 1] == 0xD8) {
                    start = i; have_start = 1; scan = i + 2; break;
                }
            }
        }
        if (have_start) {
            for (uint32_t i = scan; i + 1 < n; i++) {
                if (photo_buf[i] == 0xFF && photo_buf[i + 1] == 0xD9) {
                    len = i + 2 - start; break;
                }
            }
            if (len == 0) scan = n - 1;
        }
    }
    HAL_GPIO_WritePin(SPI1_CS_GPIO_Port, SPI1_CS_Pin, GPIO_PIN_SET);

    if (len == 0) {
        printf("CAPTURE: BLAD - brak poprawnego JPEG (start=%d, odczytano %lu B, pierwsze: %02X %02X %02X %02X)\r\n",
               have_start, (unsigned long)n,
               photo_buf[0], photo_buf[1], photo_buf[2], photo_buf[3]);
        spi_write_reg(ARDUCHIP_FIFO, FIFO_CLEAR_MASK);
        return 0;
    }
    if (start) memmove(photo_buf, photo_buf + start, len);
    printf("CAPTURE: JPEG = %lu B (offset startu = %lu)\r\n", (unsigned long)len, (unsigned long)start);

    printf("HEAD:");
    for (int i = 0; i < 32; i++) printf(" %02X", photo_buf[i]);
    printf("\r\n");

    for (uint32_t i = 0; i + 1 < n; i++) {
        if (photo_buf[i] == 0xFF && (photo_buf[i + 1] == 0xD8 || photo_buf[i + 1] == 0xD9))
            printf("MARKER %02X @ %lu\r\n", photo_buf[i + 1], (unsigned long)i);
    }

    /* 8. Skasuj CAP_DONE - FIFO juz odczytane. */
    spi_write_reg(ARDUCHIP_FIFO, FIFO_CLEAR_MASK);

    /* 9. Wykryj piane, zaznacz linie i wyslij; w razie bledu wyslij czysty JPEG. */
    if (!foam_send_annotated(huart, photo_buf, len)) {
        printf("CAPTURE: nie da sie zdekodowac, wysylam JPEG\r\n");
        printf("CAPTURE: jpeg = %lu bajtow\r\n", (unsigned long)len);
        HAL_UART_Transmit(huart, photo_buf, (uint16_t)len, HAL_MAX_DELAY);
    }

    printf("\r\nCAPTURE: wyslano\r\n");
    return 1;
}
