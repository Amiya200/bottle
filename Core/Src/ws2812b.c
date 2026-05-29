#pragma GCC optimize("Os")
#include "ws2812b.h"
#include <string.h>

/* ─── DMA buffer — uint8_t saves 300 bytes vs uint16_t ─────── */
static uint8_t  s_dma_buf[WS2812B_DMA_BUF_SIZE];
static RGB_t    s_leds[WS2812B_NUM_LEDS];
static RGB_t    s_leds_shadow[WS2812B_NUM_LEDS];   /* last frame actually sent */
static TIM_HandleTypeDef *s_htim = NULL;
static volatile uint8_t   s_busy = 0;
static uint8_t            s_dirty = 1;             /* force first send         */

/* Pattern state */
static LED_Pattern_t s_pattern       = LED_PATTERN_NONE;
static uint32_t      s_pattern_tick  = 0;
static uint32_t      s_blink_tick    = 0;
static uint8_t       s_blink_phase   = 0;
static uint8_t       s_pulse_count   = 0;
static uint8_t       s_sweep_pos     = 0;
static uint8_t       s_wave_pos      = 0;
static RGB_t         s_lamp_color    = {255, 255, 255};
static RGB_t         s_custom_remind = {0,   255, 0};
static uint8_t       s_charge_pct    = 0;

static void WS2812B_ReconfigTimer(void)
{
    HAL_TIM_PWM_Stop_DMA(s_htim, TIM_CHANNEL_1);

    /* FIX 1: CubeMX configured TIM1 as a SLAVE in external-clock mode
     * (SMCR.SMS = External Clock Mode 1, TS = ITR0). In that mode TIM1 only
     * counts on trigger edges from another timer and will NOT generate any
     * PWM from its own clock -> the WS2812B line stays dead. Clear SMCR so
     * TIM1 runs from the internal 48 MHz clock. */
    s_htim->Instance->SMCR = 0U;

    /* 48 MHz / (ARR+1) = 48e6 / 60 = 800 kHz bit clock */
    s_htim->Instance->PSC = 0;
    s_htim->Instance->ARR = 59;
    s_htim->Instance->EGR = TIM_EGR_UG;
}

void WS2812B_Init(TIM_HandleTypeDef *htim)
{
    s_htim = htim;
    WS2812B_ReconfigTimer();
    memset(s_leds,        0, sizeof(s_leds));
    memset(s_leds_shadow, 0xFF, sizeof(s_leds_shadow)); /* != s_leds -> dirty */
    memset(s_dma_buf,     0, sizeof(s_dma_buf));
    s_dirty = 1;

    /* Reconfigure DMA channel: MSIZE=8-bit (byte), PSIZE=16-bit (halfword). */
    if (s_htim->hdma[TIM_DMA_ID_CC1] != NULL) {
        uint32_t ccr = s_htim->hdma[TIM_DMA_ID_CC1]->Instance->CCR;
        ccr &= ~(0x0FUL << 8);
        ccr |=  (0x01UL << 8);
        s_htim->hdma[TIM_DMA_ID_CC1]->Instance->CCR = ccr;
    }
}

/* ─── Pack RGB → DMA buffer (GRB bit order, MSB first per datasheet) ── */
static void WS2812B_Pack(void)
{
    uint16_t idx = 0;
    for (uint8_t led = 0; led < WS2812B_NUM_LEDS; led++) {
        uint32_t grb = ((uint32_t)s_leds[led].g << 16)
                     | ((uint32_t)s_leds[led].r <<  8)
                     |  (uint32_t)s_leds[led].b;
        for (int8_t bit = 23; bit >= 0; bit--) {
            s_dma_buf[idx++] = (grb & (1UL << bit)) ? WS2812B_T1H : WS2812B_T0H;
        }
    }
    for (uint16_t r = 0; r < WS2812B_RESET_PULSES; r++) {
        s_dma_buf[idx++] = 0;
    }
}

void WS2812B_Send(void)
{
    if (s_busy) return;
    WS2812B_Pack();
    memcpy(s_leds_shadow, s_leds, sizeof(s_leds_shadow));
    s_dirty = 0;
    s_busy = 1;
    HAL_TIM_PWM_Start_DMA(s_htim, TIM_CHANNEL_1,
                          (uint32_t *)s_dma_buf, WS2812B_DMA_BUF_SIZE);
}

void WS2812B_DMAComplete_Callback(void)
{
    HAL_TIM_PWM_Stop_DMA(s_htim, TIM_CHANNEL_1);
    s_busy = 0;
}

uint8_t WS2812B_IsBusy(void) { return s_busy; }

/* ─── FIX 2: DMA transfer-complete hook ───────────────────────
 * HAL raises HAL_TIM_PWM_PulseFinishedCallback when the channel's DMA
 * transfer completes. Without this, s_busy was never cleared after the first
 * Send() so the ring latched one frame and froze. Override the __weak HAL
 * stub; gate on TIM1 since only TIM1 CH1 drives the LEDs. */
void HAL_TIM_PWM_PulseFinishedCallback(TIM_HandleTypeDef *htim)
{
    if (htim->Instance == TIM1) {
        WS2812B_DMAComplete_Callback();
    }
}

/* ─── FIX 3: dirty tracking — only re-send when the framebuffer changes ── */
void WS2812B_SetAll(RGB_t color)
{
    for (uint8_t i = 0; i < WS2812B_NUM_LEDS; i++) {
        if (s_leds[i].r != color.r || s_leds[i].g != color.g || s_leds[i].b != color.b)
            s_dirty = 1;
        s_leds[i] = color;
    }
}

void WS2812B_SetPixel(uint8_t idx, RGB_t color)
{
    if (idx < WS2812B_NUM_LEDS) {
        if (s_leds[idx].r != color.r || s_leds[idx].g != color.g || s_leds[idx].b != color.b)
            s_dirty = 1;
        s_leds[idx] = color;
    }
}

void WS2812B_SetPattern(LED_Pattern_t pattern)
{
    if (s_pattern == pattern) return;
    s_pattern      = pattern;
    s_pattern_tick = HAL_GetTick();
    s_blink_phase  = 0;
    s_pulse_count  = 0;
    s_sweep_pos    = 0;
    s_wave_pos     = 0;
    s_dirty        = 1;
}

void WS2812B_SetLampColor(RGB_t color)          { s_lamp_color    = color; }
void WS2812B_SetCustomReminderColor(RGB_t c)     { s_custom_remind = c;    }
void WS2812B_SetChargingLevel(uint8_t pct)
{
    if (pct != s_charge_pct) s_dirty = 1;
    s_charge_pct = pct;
}

static RGB_t ScaleBright(RGB_t c, uint8_t b)
{
    return RGB((uint8_t)((uint16_t)c.r * b / 255U),
               (uint8_t)((uint16_t)c.g * b / 255U),
               (uint8_t)((uint16_t)c.b * b / 255U));
}

static void WS2812B_SendIfDirty(void)
{
    if (s_dirty && !s_busy) WS2812B_Send();
}

void WS2812B_Update(void)
{
    if (s_busy) return;

    uint32_t now = HAL_GetTick();
    uint32_t dt  = now - s_blink_tick;

    switch (s_pattern) {

    case LED_PATTERN_ALL_OFF:
    case LED_PATTERN_NONE:
        WS2812B_SetAll(RGB_OFF);
        WS2812B_SendIfDirty();
        return;

    case LED_PATTERN_HYDRATION_HIGH:
    case LED_PATTERN_HYDRATION_MID:
    case LED_PATTERN_HYDRATION_LOW: {
        RGB_t col = (s_pattern == LED_PATTERN_HYDRATION_HIGH) ? s_custom_remind :
                    (s_pattern == LED_PATTERN_HYDRATION_MID)  ? RGB_AMBER : RGB_RED;
        if (now - s_pattern_tick > 3000U) {
            s_pattern = LED_PATTERN_ALL_OFF;
            WS2812B_SetAll(RGB_OFF); WS2812B_SendIfDirty(); return;
        }
        uint8_t on = (uint8_t)(((now - s_pattern_tick) / 300U) % 2U == 0U);
        WS2812B_SetAll(on ? col : RGB_OFF);
        break;
    }

    case LED_PATTERN_PURITY_ALERT:
    case LED_PATTERN_TEMP_ALERT: {
        RGB_t    col   = (s_pattern == LED_PATTERN_PURITY_ALERT) ? RGB_PURPLE : RGB_ORANGE;
        uint32_t phase = now - s_pattern_tick;
        uint8_t  on    = (uint8_t)((phase < 80U) || (phase >= 200U && phase < 280U));
        if (phase > 400U) { s_pattern = LED_PATTERN_ALL_OFF; WS2812B_SetAll(RGB_OFF); WS2812B_SendIfDirty(); return; }
        WS2812B_SetAll(on ? col : RGB_OFF);
        break;
    }

    case LED_PATTERN_CALIBRATION: {
        if (dt > 120U) {
            s_blink_tick = now;
            s_wave_pos   = (uint8_t)((s_wave_pos + 1U) % WS2812B_NUM_LEDS);
        }
        for (uint8_t i = 0; i < WS2812B_NUM_LEDS; i++) {
            uint8_t dist = (uint8_t)((WS2812B_NUM_LEDS + i - s_wave_pos) % WS2812B_NUM_LEDS);
            uint8_t b    = (dist == 0U) ? 255U : (dist == 1U || dist == WS2812B_NUM_LEDS - 1U) ? 100U : 20U;
            WS2812B_SetPixel(i, ScaleBright(RGB_AMBER, b));
        }
        break;
    }

    case LED_PATTERN_DRINK_CONFIRM: {
        uint32_t p = now - s_pattern_tick;
        if (p > 1000U) { s_pattern = LED_PATTERN_ALL_OFF; WS2812B_SetAll(RGB_OFF); WS2812B_SendIfDirty(); return; }
        uint32_t phase = p % 500U;
        uint8_t  b     = (phase < 250U) ? (uint8_t)(phase * 255U / 250U)
                                         : (uint8_t)((500U - phase) * 255U / 250U);
        WS2812B_SetAll(ScaleBright(RGB_GREEN, b));
        break;
    }

    case LED_PATTERN_SYNC_SUCCESS: {
        if (dt > 60U) { s_blink_tick = now; s_sweep_pos++; }
        if (s_sweep_pos >= WS2812B_NUM_LEDS + 3U) {
            s_pattern = LED_PATTERN_ALL_OFF; WS2812B_SetAll(RGB_OFF); WS2812B_SendIfDirty(); return;
        }
        for (uint8_t i = 0; i < WS2812B_NUM_LEDS; i++) {
            WS2812B_SetPixel(i, (i == s_sweep_pos) ? RGB_CYAN : RGB_OFF);
        }
        break;
    }

    case LED_PATTERN_CHARGING_BAR: {
        uint8_t lit = (uint8_t)((uint32_t)s_charge_pct * WS2812B_NUM_LEDS / 100U);
        if (lit > WS2812B_NUM_LEDS) lit = WS2812B_NUM_LEDS;
        for (uint8_t i = 0; i < WS2812B_NUM_LEDS; i++) {
            if (i < lit) {
                WS2812B_SetPixel(i, RGB_GREEN);
            } else if (i == lit && s_charge_pct < 100U) {
                uint8_t on = (uint8_t)((now / 600U) % 2U == 0U);
                WS2812B_SetPixel(i, on ? RGB_GREEN : RGB_OFF);
            } else {
                WS2812B_SetPixel(i, RGB_OFF);
            }
        }
        break;
    }

    case LED_PATTERN_LOW_BATTERY: {
        uint32_t p = now - s_pattern_tick;
        if (p > 2400U) { s_pattern = LED_PATTERN_ALL_OFF; WS2812B_SetAll(RGB_OFF); WS2812B_SendIfDirty(); return; }
        uint32_t phase = p % 800U;
        uint8_t  b     = (phase < 400U) ? (uint8_t)(phase * 200U / 400U)
                                         : (uint8_t)((800U - phase) * 200U / 400U);
        WS2812B_SetAll(ScaleBright(RGB_RED, b));
        break;
    }

    case LED_PATTERN_LAMP_MODE: {
        if (dt > 80U) {
            s_blink_tick = now;
            s_wave_pos   = (uint8_t)((s_wave_pos + 1U) % WS2812B_NUM_LEDS);
        }
        static const uint8_t wave_lut[] = {255,200,150,100,70,40,20,10,5,2};
        for (uint8_t i = 0; i < WS2812B_NUM_LEDS; i++) {
            uint8_t dist = (uint8_t)((WS2812B_NUM_LEDS + i - s_wave_pos) % WS2812B_NUM_LEDS);
            WS2812B_SetPixel(i, ScaleBright(s_lamp_color, wave_lut[dist]));
        }
        break;
    }

    case LED_PATTERN_REGISTRATION: {
        uint32_t cycle = (now - s_pattern_tick) % 2000U;
        uint8_t  b     = (cycle < 1000U) ? (uint8_t)(cycle * 255U / 1000U)
                                          : (uint8_t)((2000U - cycle) * 255U / 1000U);
        WS2812B_SetAll(ScaleBright(RGB_BLUE, b));
        break;
    }

    case LED_PATTERN_FACTORY_RESET_WARN:
    case LED_PATTERN_ERROR: {
        uint32_t p = now - s_pattern_tick;
        if (p > 2500U) { s_pattern = LED_PATTERN_ALL_OFF; WS2812B_SetAll(RGB_OFF); WS2812B_SendIfDirty(); return; }
        uint8_t on  = (uint8_t)((p / 250U) % 2U == 0U);
        RGB_t   col = (s_pattern == LED_PATTERN_FACTORY_RESET_WARN) ? RGB_RED : RGB_WHITE;
        WS2812B_SetAll(on ? col : RGB_OFF);
        break;
    }

    default: break;
    }

    WS2812B_SendIfDirty();
}
