/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Main program body
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include <stdbool.h>
#include "Adafruit_ST7735_Macros.h"
#include "Adafruit_TFTShield18_Macros.h"
#include "Adafruit_TFTShield18_API.h"
#include "Adafruit_ST7735_API.h"
#include <string.h>
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
/* ---------------- Space Defender: game settings and types ---------------- */
#define FIELD_W         128
#define FIELD_H         140     /* screen is 160 tall; top 20 px are the HUD */
#define SIM_STEP_MS     33      /* one game update (about 30 per second)     */

#define SHIP_W          11
#define SHIP_H          10
#define SHIP_Y          (FIELD_H - SHIP_H - 4)

#define MAX_HP          4
#define INVULN_MS       1500    /* CUSTOM #2 */
#define WAVE_MS         30000   /* CUSTOM #1: a new wave every 30 s          */
#define SHIELD_MAX_MS   2500    /* how long a full shield can stay up        */
#define SHIELD_MIN_MS   500     /* charge needed to raise it again           */

/* Order matches buttons S1..S4 */
typedef enum { WPN_SINGLE = 0, WPN_SPREAD, WPN_RAPID, WPN_SHIELD, WPN_COUNT } Weapon;

typedef struct
{
    uint32_t timeMs;        /* survival time                                 */
    uint8_t  hp;
    uint8_t  wave;          /* 1..3                                          */
    uint8_t  shieldUp;
    Weapon   weapon;
    int16_t  shipX;         /* left edge of the ship                         */
} GameInfo;

/* Provided by the platform */
uint32_t Game_Random(void);

void Game_Reset(void);
/* Advance one step. pressed: bit i set if button S(i+1) was newly pressed. */
void Game_Step(uint8_t pressed, int16_t shipX);
const GameInfo *Game_Info(void);
/* 0..100: weapon cooldown progress, or shield charge */
uint8_t Game_ReadyPercent(void);
/* Draw the play field. fb holds FIELD_W * FIELD_H byte-swapped RGB565 pixels */
void Game_Render(uint16_t *fb);

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

COM_InitTypeDef BspCOMInit;

I2C_HandleTypeDef hi2c1;
DMA_HandleTypeDef handle_GPDMA1_Channel6;
DMA_HandleTypeDef handle_GPDMA1_Channel5;

RNG_HandleTypeDef hrng;

SPI_HandleTypeDef hspi2;
DMA_HandleTypeDef handle_GPDMA1_Channel7;

TIM_HandleTypeDef htim1;

/* USER CODE BEGIN PV */
/* Space Defender
 *
 * Wiring
 *   Buttons S1..S4 : PC0, PC12, PC4, PC5  (to GND, internal pull-ups)
 *                    S1 single, S2 spread, S3 rapid, S4 shield
 *   LEDs 1..4 (HP) : PD2, PC11, PB0, PC10 (each through 330 ohm to GND)
 *   Potentiometer  : wiper to PA1 (Arduino A1), ends to 3V3 and GND
 *   Joystick press (SELECT, on the shield): start / back to menu
 */
#define HUD_H             (160 - FIELD_H)
#define COLOR_DKGRAY      0x2104
#define GAMEOVER_LOCK_MS  1000    /* so a late button press can't skip it */

typedef enum { STATE_WELCOME, STATE_PLAYING, STATE_GAME_OVER } State;

/* ---- Shared with the TIM2 ISR ---- */
volatile uint32_t g_ms = 0;
volatile uint8_t  g_pressed = 0;      /* latched new button presses */

extern volatile bool spiTxDone;       /* set by the SPI DMA callback */

static uint16_t framebuffer[FIELD_W * FIELD_H];

static State    state;
static uint32_t stateStartMs;
static uint32_t gameStartMs;          /* hardware time when the run began  */
static uint32_t bestMs = 0;           /* CUSTOM #3: kept until power off   */
static uint32_t potFiltered = 2048;

/* HUD cache: redraw only what changed */
static uint32_t hudSecond;
static uint8_t  hudWave, hudWeapon, hudPercent, hudHighlight;

/* External LEDs and buttons */
GPIO_TypeDef* ledPorts[4] = { GPIOD, GPIOC, GPIOB, GPIOC };
uint8_t       ledNums[4]  = { 2, 11, 0, 10 };

GPIO_TypeDef* buttonPorts[4] = { GPIOC, GPIOC, GPIOC, GPIOC };
uint8_t       buttonNums[4]  = { 0, 12, 4, 5 };
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
static void MPU_Config(void);
static void MX_GPIO_Init(void);
static void MX_GPDMA1_Init(void);
static void MX_I2C1_Init(void);
static void MX_ICACHE_Init(void);
static void MX_SPI2_Init(void);
static void MX_RNG_Init(void);
static void MX_TIM1_Init(void);
/* USER CODE BEGIN PFP */
void Game_GPIO_Init(void);
void Game_Timer_Init(void);
void Pot_Init(void);
void LEDs_Set(uint8_t mask);
uint8_t Button_Mask(void);
/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */
/* ---------------- Game logic, collision grid and sprites ----------------- */
#define MAX_ASTEROIDS   12      /* must stay <= 16: one bit each in the grid */
#define MAX_BULLETS     24
#define NUM_STARS       20

/* 2D collision grid: each cell is a bitmask of the asteroids touching it */
#define CELL            8
#define GRID_COLS       ((FIELD_W + CELL - 1) / CELL)
#define GRID_ROWS       ((FIELD_H + CELL - 1) / CELL)

/* RGB565, byte-swapped because the framebuffer is sent byte by byte */
#define RGB(c)          ((uint16_t)((((c) & 0xFF) << 8) | ((c) >> 8)))
#define C_BLACK         RGB(0x0000)
#define C_WHITE         RGB(0xFFFF)
#define C_GRAY          RGB(0x7BEF)
#define C_BROWN         RGB(0xA285)
#define C_ORANGE        RGB(0xFD20)
#define C_CYAN          RGB(0x07FF)
#define C_YELLOW        RGB(0xFFE0)
#define C_GREEN         RGB(0x07E0)
#define C_RED           RGB(0xF800)

typedef struct { int32_t x, y, vy; uint8_t size, hp, active; } Asteroid; /* y, vy in 1/16 px */
typedef struct { int16_t x, y; int8_t vx, vy; uint8_t damage, active; } Bullet;

/* CUSTOM #1: speed (1/16 px per step) and spawn interval for each wave */
static const struct { uint8_t speed; uint16_t spawnMs; } waves[3] = {
    { 16, 900 }, { 24, 650 }, { 36, 450 }
};

static const struct { uint16_t cooldownMs; uint8_t damage; } guns[3] = {
    { 350, 3 },     /* single: one shot kills a big asteroid */
    { 700, 1 },     /* spread: three angled shots            */
    { 120, 1 },     /* rapid                                 */
};

static GameInfo info;
static Asteroid ast[MAX_ASTEROIDS];
static Bullet   bul[MAX_BULLETS];
static uint16_t grid[GRID_ROWS][GRID_COLS];
static struct { uint8_t x, y; } stars[NUM_STARS];
static uint32_t nextShotMs, nextSpawnMs, invulnUntilMs;
static int32_t  shieldMs;

const GameInfo *Game_Info(void) { return &info; }

void Game_Reset(void)
{
    memset(&info, 0, sizeof(info));
    memset(ast, 0, sizeof(ast));
    memset(bul, 0, sizeof(bul));
    info.hp     = MAX_HP;
    info.wave   = 1;
    info.weapon = WPN_SINGLE;
    info.shipX  = (FIELD_W - SHIP_W) / 2;
    nextShotMs = 0;
    nextSpawnMs = 1000;
    invulnUntilMs = 0;
    shieldMs = SHIELD_MAX_MS;

    for (int i = 0; i < NUM_STARS; i++)
    {
        stars[i].x = (uint8_t)(Game_Random() % FIELD_W);
        stars[i].y = (uint8_t)(Game_Random() % FIELD_H);
    }
}

uint8_t Game_ReadyPercent(void)
{
    if (info.weapon == WPN_SHIELD)
        return (uint8_t)(shieldMs * 100 / SHIELD_MAX_MS);

    uint32_t cd = guns[info.weapon].cooldownMs;
    if (info.timeMs >= nextShotMs || nextShotMs - info.timeMs > cd)
        return 100;
    return (uint8_t)(100 - (nextShotMs - info.timeMs) * 100 / cd);
}

/* ------------------------------- collision ------------------------------ */
static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* Returns the bitmask of asteroids in the cells covered by a rectangle.
 * If stamp != 0, also marks those bits in the cells. */
static uint16_t Grid_Rect(int x, int y, int w, int h, uint16_t stamp)
{
    if (x + w <= 0 || x >= FIELD_W || y + h <= 0 || y >= FIELD_H)
        return 0;

    uint16_t found = 0;
    int c1 = clampi(x, 0, FIELD_W - 1) / CELL, c2 = clampi(x + w - 1, 0, FIELD_W - 1) / CELL;
    int r1 = clampi(y, 0, FIELD_H - 1) / CELL, r2 = clampi(y + h - 1, 0, FIELD_H - 1) / CELL;

    for (int r = r1; r <= r2; r++)
        for (int c = c1; c <= c2; c++)
        {
            grid[r][c] |= stamp;
            found |= grid[r][c];
        }
    return found;
}

/* The grid narrows the search; this confirms the pixels really overlap */
static int Overlaps(const Asteroid *a, int x, int y, int w, int h)
{
    int ay = a->y / 16;
    return x < a->x + a->size && x + w > a->x && y < ay + a->size && y + h > ay;
}

/* ------------------------------- spawning ------------------------------- */
static void Spawn_Asteroid(void)
{
    for (int i = 0; i < MAX_ASTEROIDS; i++)
    {
        if (ast[i].active)
            continue;
        uint8_t big = (Game_Random() % 4) == 0;
        ast[i].size   = big ? 15 : 9;
        ast[i].hp     = big ? 3 : 1;
        ast[i].x      = (int32_t)(Game_Random() % (uint32_t)(FIELD_W - ast[i].size + 1));
        ast[i].y      = -(int32_t)ast[i].size * 16;
        ast[i].vy     = waves[info.wave - 1].speed + (int32_t)(Game_Random() % 6);
        ast[i].active = 1;
        return;
    }
}

static void Add_Bullet(int x, int vx, uint8_t damage)
{
    for (int i = 0; i < MAX_BULLETS; i++)
    {
        if (bul[i].active)
            continue;
        bul[i] = (Bullet){ (int16_t)x, SHIP_Y - 4, (int8_t)vx, -5, damage, 1 };
        return;
    }
}

static void Fire(void)
{
    if (info.weapon == WPN_SHIELD || info.timeMs < nextShotMs)
        return;

    int x = info.shipX + SHIP_W / 2 - 1;
    uint8_t dmg = guns[info.weapon].damage;

    Add_Bullet(x, 0, dmg);
    if (info.weapon == WPN_SPREAD)
    {
        Add_Bullet(x, -2, dmg);
        Add_Bullet(x,  2, dmg);
    }
    nextShotMs = info.timeMs + guns[info.weapon].cooldownMs;
}

/* -------------------------------- update -------------------------------- */
void Game_Step(uint8_t pressed, int16_t shipX)
{
    if (info.hp == 0)
        return;

    info.timeMs += SIM_STEP_MS;
    info.shipX = (int16_t)clampi(shipX, 0, FIELD_W - SHIP_W);

    for (int i = 0; i < WPN_COUNT; i++)
        if (pressed & (1u << i))
            info.weapon = (Weapon)i;

    uint32_t w = 1 + info.timeMs / WAVE_MS;
    info.wave = (uint8_t)(w > 3 ? 3 : w);

    /* shield: drains while raised, recharges (slowly) while another weapon is out */
    if (info.weapon == WPN_SHIELD)
    {
        if (!info.shieldUp && shieldMs >= SHIELD_MIN_MS)
            info.shieldUp = 1;
        if (info.shieldUp)
        {
            shieldMs -= SIM_STEP_MS;
            if (shieldMs <= 0) { shieldMs = 0; info.shieldUp = 0; }
        }
    }
    else
    {
        info.shieldUp = 0;
        shieldMs = clampi(shieldMs + SIM_STEP_MS / 4, 0, SHIELD_MAX_MS);
    }

    if (info.timeMs >= nextSpawnMs)
    {
        Spawn_Asteroid();
        nextSpawnMs = info.timeMs + waves[info.wave - 1].spawnMs;
    }

    Fire();

    for (int i = 0; i < NUM_STARS; i++)
        stars[i].y = (uint8_t)((stars[i].y + 1) % FIELD_H);

    /* move asteroids and rebuild the grid */
    memset(grid, 0, sizeof(grid));
    for (int i = 0; i < MAX_ASTEROIDS; i++)
    {
        if (!ast[i].active)
            continue;
        ast[i].y += ast[i].vy;
        if (ast[i].y / 16 >= FIELD_H)
            ast[i].active = 0;
        else
            Grid_Rect(ast[i].x, ast[i].y / 16, ast[i].size, ast[i].size, (uint16_t)(1u << i));
    }

    /* bullets vs asteroids */
    for (int b = 0; b < MAX_BULLETS; b++)
    {
        Bullet *s = &bul[b];
        if (!s->active)
            continue;
        s->x += s->vx;
        s->y += s->vy;
        if (s->y < -4 || s->x < -2 || s->x >= FIELD_W)
        {
            s->active = 0;
            continue;
        }
        /* the rectangle includes the path just travelled, so nothing is skipped */
        uint16_t near = Grid_Rect(s->x, s->y, 2, 4 - s->vy, 0);
        for (int i = 0; near != 0; i++, near >>= 1)
        {
            if ((near & 1u) && ast[i].active && Overlaps(&ast[i], s->x, s->y, 2, 4 - s->vy))
            {
                s->active = 0;
                if (ast[i].hp <= s->damage) ast[i].active = 0;
                else                        ast[i].hp -= s->damage;
                break;
            }
        }
    }

    /* ship vs asteroids (hitbox is a little smaller than the sprite) */
    int hx = info.shipX + 1, hy = SHIP_Y + 2, hw = SHIP_W - 2, hh = SHIP_H - 2;
    if (info.shieldUp)
    {
        hx = info.shipX - 3; hy = SHIP_Y - 3; hw = SHIP_W + 6; hh = SHIP_H + 6;
    }

    uint16_t near = Grid_Rect(hx, hy, hw, hh, 0);
    for (int i = 0; near != 0; i++, near >>= 1)
    {
        if (!(near & 1u) || !ast[i].active || !Overlaps(&ast[i], hx, hy, hw, hh))
            continue;

        if (info.shieldUp)
        {
            ast[i].active = 0;                  /* shield destroys it        */
        }
        else if (info.timeMs >= invulnUntilMs)
        {
            ast[i].active = 0;
            info.hp--;
            invulnUntilMs = info.timeMs + INVULN_MS;
            if (info.hp == 0)
                return;
        }
    }
}

/* ------------------------------- drawing -------------------------------- */
static void Rect(uint16_t *fb, int x, int y, int w, int h, uint16_t c)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            if (i >= 0 && i < FIELD_W && j >= 0 && j < FIELD_H)
                fb[j * FIELD_W + i] = c;
}

static void Draw_Asteroid(uint16_t *fb, const Asteroid *a)
{
    int r = a->size / 2;
    int cx = a->x + r, cy = a->y / 16 + r;

    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++)
            if (dx * dx + dy * dy <= r * r + r)
                Rect(fb, cx + dx, cy + dy, 1, 1, C_BROWN);

    Rect(fb, cx - r / 2, cy - r / 2, 2, 2, C_GRAY);     /* craters */
    Rect(fb, cx + r / 3, cy + r / 4, 2, 2, C_GRAY);
}

static void Draw_Ship(uint16_t *fb)
{
    static const char *const art[SHIP_H] = {
        ".....W.....",
        ".....W.....",
        "....WCW....",
        "....WCW....",
        "...WWWWW...",
        "..WWWWWWW..",
        "WWWWWWWWWWW",
        "WWW.WWW.WWW",
        "W...O.O...W",
        "....O.O....",
    };

    for (int j = 0; j < SHIP_H; j++)
        for (int i = 0; i < SHIP_W; i++)
        {
            char p = art[j][i];
            if (p != '.')
                Rect(fb, info.shipX + i, SHIP_Y + j, 1, 1,
                     p == 'W' ? C_WHITE : (p == 'C' ? C_CYAN : C_ORANGE));
        }
}

void Game_Render(uint16_t *fb)
{
    memset(fb, 0, FIELD_W * FIELD_H * sizeof(uint16_t));

    for (int i = 0; i < NUM_STARS; i++)
        Rect(fb, stars[i].x, stars[i].y, 1, 1, C_GRAY);

    for (int i = 0; i < MAX_ASTEROIDS; i++)
        if (ast[i].active)
            Draw_Asteroid(fb, &ast[i]);

    for (int i = 0; i < MAX_BULLETS; i++)
        if (bul[i].active)
            Rect(fb, bul[i].x, bul[i].y, 2, 4,
                 bul[i].damage > 1 ? C_CYAN : (bul[i].vx ? C_GREEN : C_YELLOW));

    /* blink the ship while invulnerable */
    if (info.timeMs >= invulnUntilMs || ((info.timeMs / 100) & 1))
        Draw_Ship(fb);

    if (info.shieldUp)
    {
        int x = info.shipX - 3, y = SHIP_Y - 3, w = SHIP_W + 6, h = SHIP_H + 6;
        Rect(fb, x + 2, y, w - 4, 1, C_CYAN);
        Rect(fb, x + 2, y + h - 1, w - 4, 1, C_CYAN);
        Rect(fb, x, y + 2, 1, h - 4, C_CYAN);
        Rect(fb, x + w - 1, y + 2, 1, h - 4, C_CYAN);
    }
}

/* ---------------- Hardware, screens and HUD ------------------------------ */
void Game_GPIO_Init(void)
{
    RCC->AHB2ENR |= (RCC_AHB2ENR_GPIOBEN | RCC_AHB2ENR_GPIOCEN | RCC_AHB2ENR_GPIODEN);
    __IO uint32_t tmpreg = RCC->AHB2ENR;
    (void)tmpreg;

    for (int i = 0; i < 4; i++)
    {
        /* LED pin = output */
        ledPorts[i]->MODER &= ~(3u << (ledNums[i] * 2));
        ledPorts[i]->MODER |=  (1u << (ledNums[i] * 2));

        /* button pin = input with pull-up (pressed reads 0) */
        buttonPorts[i]->MODER &= ~(3u << (buttonNums[i] * 2));
        buttonPorts[i]->PUPDR &= ~(3u << (buttonNums[i] * 2));
        buttonPorts[i]->PUPDR |=  (1u << (buttonNums[i] * 2));
    }
    LEDs_Set(0);
}

void LEDs_Set(uint8_t mask)
{
    for (int i = 0; i < 4; i++)
    {
        if (mask & (1u << i))
            ledPorts[i]->ODR |=  (1u << ledNums[i]);
        else
            ledPorts[i]->ODR &= ~(1u << ledNums[i]);
    }
}

/* bit i = 1 when button S(i+1) is pressed (S1 -> 0x01, S3 -> 0x04) */
uint8_t Button_Mask(void)
{
    uint8_t m = 0;
    for (int i = 0; i < 4; i++)
    {
        if ((buttonPorts[i]->IDR & (1u << buttonNums[i])) == 0)
            m |= (1u << i);
    }
    return m;
}

/* ---------------------------- TIM2 : 1 ms tick -------------------------- */
void Game_Timer_Init(void)
{
    RCC->APB1LENR |= RCC_APB1LENR_TIM2EN;
    __IO uint32_t tmp = RCC->APB1LENR;
    (void)tmp;

    TIM2->CR1  = 0;
    TIM2->PSC  = (HAL_RCC_GetPCLK1Freq() / 1000000u) - 1u;
    TIM2->ARR  = 1000u - 1u;
    TIM2->EGR  = TIM_EGR_UG;
    TIM2->SR   = ~TIM_SR_UIF;
    TIM2->DIER |= TIM_DIER_UIE;

    HAL_NVIC_SetPriority(TIM2_IRQn, 5, 0);
    HAL_NVIC_EnableIRQ(TIM2_IRQn);

    TIM2->CR1 |= TIM_CR1_CEN;
}

static void Wait_Ms(uint32_t ms)
{
    uint32_t start = g_ms;
    while ((g_ms - start) <= ms) { }
}

/* Called every 1 ms by TIM2: keeps time and debounces the buttons */
static void Game_Tick(void)
{
    static uint8_t last = 0, stable = 0;

    g_ms++;
    if ((g_ms % 5) == 0)
    {
        uint8_t now = Button_Mask();
        if (now == last && now != stable)     /* same for two samples */
        {
            g_pressed |= (uint8_t)(now & ~stable);
            stable = now;
        }
        last = now;
    }
}

static uint8_t Take_Presses(void)
{
    __disable_irq();
    uint8_t p = g_pressed;
    g_pressed = 0;
    __enable_irq();
    return p;
}

/* ---------------------- ADC1 on PA1 (channel 1) ------------------------ */
/* Register level, because the ADC HAL driver isn't part of this project. */
void Pot_Init(void)
{
    RCC->AHB2ENR |= RCC_AHB2ENR_GPIOAEN | RCC_AHB2ENR_ADCEN;
    __IO uint32_t tmp = RCC->AHB2ENR;
    (void)tmp;

    GPIOA->MODER |=  (3u << (1 * 2));               /* analog mode */
    GPIOA->PUPDR &= ~(3u << (1 * 2));

    ADC12_COMMON->CCR |= ADC_CCR_CKMODE;            /* ADC clock = HCLK / 4 */

    ADC1->CR &= ~ADC_CR_DEEPPWD;
    ADC1->CR |= ADC_CR_ADVREGEN;
    Wait_Ms(1);                                     /* regulator start-up */

    ADC1->CR |= ADC_CR_ADCAL;
    while (ADC1->CR & ADC_CR_ADCAL) { }
    Wait_Ms(1);

    ADC1->ISR = ADC_ISR_ADRDY;
    ADC1->CR |= ADC_CR_ADEN;
    while (!(ADC1->ISR & ADC_ISR_ADRDY)) { }

    ADC1->SMPR1 = 6u << ADC_SMPR1_SMP1_Pos;         /* long sample time */
    ADC1->SQR1  = 1u << ADC_SQR1_SQ1_Pos;           /* one conversion: ch 1 */
}

static uint32_t Pot_Read(void)
{
    ADC1->CR |= ADC_CR_ADSTART;
    while (!(ADC1->ISR & ADC_ISR_EOC)) { }
    return ADC1->DR;                                /* 0..4095, clears EOC */
}

/* Smooth the reading and scale it to the ship's X position */
static int16_t Ship_X_From_Pot(void)
{
    potFiltered = (potFiltered * 3 + Pot_Read()) / 4;

    int32_t v = (int32_t)potFiltered - 60;          /* small end margins */
    if (v < 0)    v = 0;
    if (v > 3975) v = 3975;
    return (int16_t)(v * (FIELD_W - SHIP_W) / 3975);
}

uint32_t Game_Random(void)
{
    uint32_t r = 0;
    HAL_RNG_GenerateRandomNumber(&hrng, &r);
    return r;
}

/* ------------------------------ display -------------------------------- */
/* Send the whole play field in one DMA transfer (no flicker) */
static void Push_Field(void)
{
    HAL_GPIO_WritePin(DISP_CS_GPIO_Port, DISP_CS_Pin, GPIO_PIN_RESET);
    Display_setAddrWindow(0, HUD_H, FIELD_W, FIELD_H);

    spiTxDone = false;
    if (HAL_SPI_Transmit_DMA(&hspi2, (uint8_t *)framebuffer, sizeof(framebuffer)) != HAL_OK)
        Error_Handler();
    while (!spiTxDone) { }
    while (!__HAL_SPI_GET_FLAG(&hspi2, SPI_FLAG_TXC)) { }

    HAL_GPIO_WritePin(DISP_CS_GPIO_Port, DISP_CS_Pin, GPIO_PIN_SET);
}

static void Text(int16_t x, int16_t y, uint8_t size, uint16_t color, const char *s)
{
    Display_setTextSize(size, size);
    Display_setTextColorWithBg(color, ST7735_BLACK);
    Display_setCursor(x, y);
    Display_print(s);
}

static void Format_Time(char *out, size_t n, uint32_t ms)
{
    uint32_t s = ms / 1000;
    snprintf(out, n, "%02u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

static void Draw_HUD(void)
{
    static const char *const names[WPN_COUNT] = { "SINGLE", "SPREAD", "RAPID ", "SHIELD" };
    const GameInfo *g = Game_Info();
    char buf[16];

    if (g->timeMs / 1000 != hudSecond)
    {
        hudSecond = g->timeMs / 1000;
        Format_Time(buf, sizeof(buf), g->timeMs);
        Text(2, 1, 1, ST7735_WHITE, buf);
    }

    /* wave number flashes yellow for 2 s when a new wave starts */
    uint8_t highlight = g->wave > 1 && g->timeMs < (uint32_t)(g->wave - 1) * WAVE_MS + 2000;
    if (g->wave != hudWave || highlight != hudHighlight)
    {
        hudWave = g->wave;
        hudHighlight = highlight;
        snprintf(buf, sizeof(buf), "WAVE %u", (unsigned)g->wave);
        Text(90, 1, 1, highlight ? ST7735_YELLOW : ST7735_WHITE, buf);
    }

    if ((uint8_t)g->weapon != hudWeapon)
    {
        hudWeapon = (uint8_t)g->weapon;
        Text(2, 11, 1, ST7735_YELLOW, names[g->weapon]);
        hudPercent = 255;                           /* force bar redraw */
    }

    uint8_t pct = Game_ReadyPercent();
    if (pct != hudPercent)
    {
        hudPercent = pct;
        int16_t w = (int16_t)(pct * 80 / 100);
        if (w > 0)
            Display_fillRect(44, 12, w, 5, pct == 100 ? ST7735_GREEN : ST7735_RED);
        if (w < 80)
            Display_fillRect(44 + w, 12, 80 - w, 5, COLOR_DKGRAY);
    }
}

static void Show_Welcome(void)
{
    char t[8], line[20];

    Display_fillScreen(ST7735_BLACK);
    Text(34, 8, 2, ST7735_CYAN, "SPACE");
    Text(16, 28, 2, ST7735_CYAN, "DEFENDER");

    Format_Time(t, sizeof(t), bestMs);
    snprintf(line, sizeof(line), "BEST  %s", t);
    Text(31, 56, 1, ST7735_YELLOW, line);

    Text(10, 76, 1, ST7735_WHITE, "S1 Single shot");
    Text(10, 86, 1, ST7735_WHITE, "S2 Spread shot");
    Text(10, 96, 1, ST7735_WHITE, "S3 Rapid shot");
    Text(10, 106, 1, ST7735_WHITE, "S4 Shield");
    Text(10, 118, 1, ST7735_WHITE, "Turn knob to move");
    Text(25, 140, 1, ST7735_GREEN, "Press to start");
}

static void Show_Game_Over(bool newBest)
{
    char t[8];

    Display_fillScreen(ST7735_BLACK);
    Text(10, 20, 2, ST7735_RED, "GAME OVER");
    Text(34, 55, 1, ST7735_WHITE, "You survived");
    Format_Time(t, sizeof(t), Game_Info()->timeMs);
    Text(34, 70, 2, ST7735_WHITE, t);
    if (newBest)
        Text(34, 100, 1, ST7735_YELLOW, "NEW RECORD!");
    Text(19, 135, 1, ST7735_GREEN, "Press for menu");
}

/* ---------------------------- state changes ---------------------------- */
static void Enter_Welcome(void)
{
    state = STATE_WELCOME;
    stateStartMs = g_ms;
    LEDs_Set(0);
    Show_Welcome();
}

static void Start_Game(void)
{
    Game_Reset();
    potFiltered = Pot_Read();
    hudSecond = 0xFFFFFFFF;
    hudWave = hudWeapon = hudPercent = hudHighlight = 255;

    Display_fillScreen(ST7735_BLACK);
    LEDs_Set((1u << MAX_HP) - 1u);
    state = STATE_PLAYING;
    gameStartMs = g_ms;
}

static void Run_Game(uint8_t pressed)
{
    const GameInfo *g = Game_Info();
    uint32_t elapsed = g_ms - gameStartMs;

    if (elapsed - g->timeMs < SIM_STEP_MS)
        return;                                     /* next step not due */

    int16_t x = Ship_X_From_Pot();

    /* run every step that is due, so game time follows the hardware timer */
    while (g->hp > 0 && elapsed - g->timeMs >= SIM_STEP_MS)
    {
        Game_Step(pressed, x);
        pressed = 0;
    }

    LEDs_Set((uint8_t)((1u << g->hp) - 1u));        /* one LED per HP */

    if (g->hp == 0)
    {
        bool newBest = g->timeMs > bestMs;
        if (newBest)
            bestMs = g->timeMs;
        state = STATE_GAME_OVER;
        stateStartMs = g_ms;
        Take_Presses();
        Show_Game_Over(newBest);
        return;
    }

    Game_Render(framebuffer);
    Push_Field();
    Draw_HUD();
}

/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */

  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* MPU Configuration--------------------------------------------------------*/
  MPU_Config();

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_GPDMA1_Init();
  MX_I2C1_Init();
  MX_ICACHE_Init();
  MX_SPI2_Init();
  MX_RNG_Init();
  MX_TIM1_Init();
  /* USER CODE BEGIN 2 */
  Game_GPIO_Init();
  Game_Timer_Init();                 /* TIM2 now ticking g_ms every 1 ms */
  Pot_Init();

  TFTShield18_create(&hi2c1);

  if (!TFTShield18_begin())
  {
      Error_Handler();
  }

  TFTShield18_tftReset(true);
  Wait_Ms(100);

  Display_create(&hspi2, DISP_CS_Pin, DISP_CS_GPIO_Port,
                 DISP_DCX_SEL_Pin, DISP_DCX_SEL_GPIO_Port);

  Display_init(INITR_BLACKTAB);
  Display_setRotation(0);
  Display_setTextWrap(false);

  TFTShield18_setBacklight(TFTSHIELD_BACKLIGHT_ON);

  Enter_Welcome();

  uint8_t  selectWas = 0, pending = 0;
  uint32_t lastPoll = 0;

  while (1)
  {
      pending |= Take_Presses();

      /* the joystick button is on the shield (I2C), so poll it less often */
      uint8_t selectEvent = 0;
      if (g_ms - lastPoll >= 50)
      {
          lastPoll = g_ms;
          uint8_t down = (TFTShield18_readButtons() & TFTSHIELD_BUTTON_IN) == 0;
          selectEvent = down && !selectWas;
          selectWas = down;
      }

      switch (state)
      {
          case STATE_WELCOME:
              if (selectEvent || pending)
                  Start_Game();
              pending = 0;
              break;

          case STATE_PLAYING:
              if (selectEvent)
              {
                  Enter_Welcome();           /* quit: run is not recorded */
                  pending = 0;
              }
              else if (g_ms - gameStartMs - Game_Info()->timeMs >= SIM_STEP_MS)
              {
                  Run_Game(pending);
                  pending = 0;
              }
              break;

          case STATE_GAME_OVER:
              if ((selectEvent || pending) && g_ms - stateStartMs >= GAMEOVER_LOCK_MS)
                  Enter_Welcome();
              pending = 0;
              break;
      }
  }
  /* USER CODE END 2 */

  
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  /** Configure the main internal regulator output voltage
  */
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE3);

  while(!__HAL_PWR_GET_FLAG(PWR_FLAG_VOSRDY)) {}

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSI48|RCC_OSCILLATORTYPE_HSI
                              |RCC_OSCILLATORTYPE_CSI;
  RCC_OscInitStruct.HSIState = RCC_HSI_ON;
  RCC_OscInitStruct.HSIDiv = RCC_HSI_DIV2;
  RCC_OscInitStruct.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
  RCC_OscInitStruct.HSI48State = RCC_HSI48_ON;
  RCC_OscInitStruct.CSIState = RCC_CSI_ON;
  RCC_OscInitStruct.CSICalibrationValue = RCC_CSICALIBRATION_DEFAULT;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLL1_SOURCE_CSI;
  RCC_OscInitStruct.PLL.PLLM = 1;
  RCC_OscInitStruct.PLL.PLLN = 45;
  RCC_OscInitStruct.PLL.PLLP = 2;
  RCC_OscInitStruct.PLL.PLLQ = 6;
  RCC_OscInitStruct.PLL.PLLR = 2;
  RCC_OscInitStruct.PLL.PLLRGE = RCC_PLL1_VCIRANGE_2;
  RCC_OscInitStruct.PLL.PLLVCOSEL = RCC_PLL1_VCORANGE_WIDE;
  RCC_OscInitStruct.PLL.PLLFRACN = 0;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2
                              |RCC_CLOCKTYPE_PCLK3;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_HSI;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV1;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV1;
  RCC_ClkInitStruct.APB3CLKDivider = RCC_HCLK_DIV1;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_1) != HAL_OK)
  {
    Error_Handler();
  }

  /** Configure the programming delay
  */
  __HAL_FLASH_SET_PROGRAM_DELAY(FLASH_PROGRAMMING_DELAY_0);
}

/**
  * @brief GPDMA1 Initialization Function
  * @param None
  * @retval None
  */
static void MX_GPDMA1_Init(void)
{

  /* USER CODE BEGIN GPDMA1_Init 0 */

  /* USER CODE END GPDMA1_Init 0 */

  /* Peripheral clock enable */
  __HAL_RCC_GPDMA1_CLK_ENABLE();

  /* GPDMA1 interrupt Init */
    HAL_NVIC_SetPriority(GPDMA1_Channel5_IRQn, 0, 0);
    HAL_NVIC_EnableIRQ(GPDMA1_Channel5_IRQn);
    HAL_NVIC_SetPriority(GPDMA1_Channel6_IRQn, 0, 0);
    HAL_NVIC_EnableIRQ(GPDMA1_Channel6_IRQn);
    HAL_NVIC_SetPriority(GPDMA1_Channel7_IRQn, 0, 0);
    HAL_NVIC_EnableIRQ(GPDMA1_Channel7_IRQn);

  /* USER CODE BEGIN GPDMA1_Init 1 */

  /* USER CODE END GPDMA1_Init 1 */
  /* USER CODE BEGIN GPDMA1_Init 2 */

  /* USER CODE END GPDMA1_Init 2 */

}

/**
  * @brief I2C1 Initialization Function
  * @param None
  * @retval None
  */
static void MX_I2C1_Init(void)
{

  /* USER CODE BEGIN I2C1_Init 0 */

  /* USER CODE END I2C1_Init 0 */

  /* USER CODE BEGIN I2C1_Init 1 */

  /* USER CODE END I2C1_Init 1 */
  hi2c1.Instance = I2C1;
  hi2c1.Init.Timing = 0x00707CBB;
  hi2c1.Init.OwnAddress1 = 0;
  hi2c1.Init.AddressingMode = I2C_ADDRESSINGMODE_7BIT;
  hi2c1.Init.DualAddressMode = I2C_DUALADDRESS_DISABLE;
  hi2c1.Init.OwnAddress2 = 0;
  hi2c1.Init.OwnAddress2Masks = I2C_OA2_NOMASK;
  hi2c1.Init.GeneralCallMode = I2C_GENERALCALL_DISABLE;
  hi2c1.Init.NoStretchMode = I2C_NOSTRETCH_DISABLE;
  if (HAL_I2C_Init(&hi2c1) != HAL_OK)
  {
    Error_Handler();
  }

  /** Configure Analogue filter
  */
  if (HAL_I2CEx_ConfigAnalogFilter(&hi2c1, I2C_ANALOGFILTER_ENABLE) != HAL_OK)
  {
    Error_Handler();
  }

  /** Configure Digital filter
  */
  if (HAL_I2CEx_ConfigDigitalFilter(&hi2c1, 0) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN I2C1_Init 2 */

  /* USER CODE END I2C1_Init 2 */

}

/**
  * @brief ICACHE Initialization Function
  * @param None
  * @retval None
  */
static void MX_ICACHE_Init(void)
{

  /* USER CODE BEGIN ICACHE_Init 0 */

  /* USER CODE END ICACHE_Init 0 */

  /* USER CODE BEGIN ICACHE_Init 1 */

  /* USER CODE END ICACHE_Init 1 */

  /** Enable instruction cache (default 2-ways set associative cache)
  */
  if (HAL_ICACHE_Enable() != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN ICACHE_Init 2 */

  /* USER CODE END ICACHE_Init 2 */

}

/**
  * @brief RNG Initialization Function
  * @param None
  * @retval None
  */
static void MX_RNG_Init(void)
{

  /* USER CODE BEGIN RNG_Init 0 */

  /* USER CODE END RNG_Init 0 */

  /* USER CODE BEGIN RNG_Init 1 */

  /* USER CODE END RNG_Init 1 */
  hrng.Instance = RNG;
  hrng.Init.ClockErrorDetection = RNG_CED_ENABLE;
  if (HAL_RNG_Init(&hrng) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN RNG_Init 2 */

  /* USER CODE END RNG_Init 2 */

}

/**
  * @brief SPI2 Initialization Function
  * @param None
  * @retval None
  */
static void MX_SPI2_Init(void)
{

  /* USER CODE BEGIN SPI2_Init 0 */

  /* USER CODE END SPI2_Init 0 */

  /* USER CODE BEGIN SPI2_Init 1 */

  /* USER CODE END SPI2_Init 1 */
  /* SPI2 parameter configuration*/
  hspi2.Instance = SPI2;
  hspi2.Init.Mode = SPI_MODE_MASTER;
  hspi2.Init.Direction = SPI_DIRECTION_1LINE;
  hspi2.Init.DataSize = SPI_DATASIZE_8BIT;
  hspi2.Init.CLKPolarity = SPI_POLARITY_LOW;
  hspi2.Init.CLKPhase = SPI_PHASE_1EDGE;
  hspi2.Init.NSS = SPI_NSS_SOFT;
  hspi2.Init.BaudRatePrescaler = SPI_BAUDRATEPRESCALER_2;
  hspi2.Init.FirstBit = SPI_FIRSTBIT_MSB;
  hspi2.Init.TIMode = SPI_TIMODE_DISABLE;
  hspi2.Init.CRCCalculation = SPI_CRCCALCULATION_DISABLE;
  hspi2.Init.CRCPolynomial = 0x7;
  hspi2.Init.NSSPMode = SPI_NSS_PULSE_ENABLE;
  hspi2.Init.NSSPolarity = SPI_NSS_POLARITY_LOW;
  hspi2.Init.FifoThreshold = SPI_FIFO_THRESHOLD_01DATA;
  hspi2.Init.MasterSSIdleness = SPI_MASTER_SS_IDLENESS_00CYCLE;
  hspi2.Init.MasterInterDataIdleness = SPI_MASTER_INTERDATA_IDLENESS_00CYCLE;
  hspi2.Init.MasterReceiverAutoSusp = SPI_MASTER_RX_AUTOSUSP_DISABLE;
  hspi2.Init.MasterKeepIOState = SPI_MASTER_KEEP_IO_STATE_DISABLE;
  hspi2.Init.IOSwap = SPI_IO_SWAP_DISABLE;
  hspi2.Init.ReadyMasterManagement = SPI_RDY_MASTER_MANAGEMENT_INTERNALLY;
  hspi2.Init.ReadyPolarity = SPI_RDY_POLARITY_HIGH;
  if (HAL_SPI_Init(&hspi2) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN SPI2_Init 2 */

  /* USER CODE END SPI2_Init 2 */

}

/**
  * @brief TIM1 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM1_Init(void)
{

  /* USER CODE BEGIN TIM1_Init 0 */

  /* USER CODE END TIM1_Init 0 */

  TIM_MasterConfigTypeDef sMasterConfig = {0};
  TIM_OC_InitTypeDef sConfigOC = {0};
  TIM_BreakDeadTimeConfigTypeDef sBreakDeadTimeConfig = {0};

  /* USER CODE BEGIN TIM1_Init 1 */

  /* USER CODE END TIM1_Init 1 */
  htim1.Instance = TIM1;
  htim1.Init.Prescaler = 0;
  htim1.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim1.Init.Period = 1400;
  htim1.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim1.Init.RepetitionCounter = 0;
  htim1.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
  if (HAL_TIM_PWM_Init(&htim1) != HAL_OK)
  {
    Error_Handler();
  }
  sMasterConfig.MasterOutputTrigger = TIM_TRGO_RESET;
  sMasterConfig.MasterOutputTrigger2 = TIM_TRGO2_RESET;
  sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
  if (HAL_TIMEx_MasterConfigSynchronization(&htim1, &sMasterConfig) != HAL_OK)
  {
    Error_Handler();
  }
  sConfigOC.OCMode = TIM_OCMODE_PWM1;
  sConfigOC.Pulse = 600;
  sConfigOC.OCPolarity = TIM_OCPOLARITY_HIGH;
  sConfigOC.OCNPolarity = TIM_OCNPOLARITY_HIGH;
  sConfigOC.OCFastMode = TIM_OCFAST_DISABLE;
  sConfigOC.OCIdleState = TIM_OCIDLESTATE_RESET;
  sConfigOC.OCNIdleState = TIM_OCNIDLESTATE_RESET;
  if (HAL_TIM_PWM_ConfigChannel(&htim1, &sConfigOC, TIM_CHANNEL_1) != HAL_OK)
  {
    Error_Handler();
  }
  sBreakDeadTimeConfig.OffStateRunMode = TIM_OSSR_DISABLE;
  sBreakDeadTimeConfig.OffStateIDLEMode = TIM_OSSI_DISABLE;
  sBreakDeadTimeConfig.LockLevel = TIM_LOCKLEVEL_OFF;
  sBreakDeadTimeConfig.DeadTime = 0;
  sBreakDeadTimeConfig.BreakState = TIM_BREAK_DISABLE;
  sBreakDeadTimeConfig.BreakPolarity = TIM_BREAKPOLARITY_HIGH;
  sBreakDeadTimeConfig.BreakFilter = 0;
  sBreakDeadTimeConfig.BreakAFMode = TIM_BREAK_AFMODE_INPUT;
  sBreakDeadTimeConfig.Break2State = TIM_BREAK2_DISABLE;
  sBreakDeadTimeConfig.Break2Polarity = TIM_BREAK2POLARITY_HIGH;
  sBreakDeadTimeConfig.Break2Filter = 0;
  sBreakDeadTimeConfig.Break2AFMode = TIM_BREAK_AFMODE_INPUT;
  sBreakDeadTimeConfig.AutomaticOutput = TIM_AUTOMATICOUTPUT_DISABLE;
  if (HAL_TIMEx_ConfigBreakDeadTime(&htim1, &sBreakDeadTimeConfig) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM1_Init 2 */

  /* USER CODE END TIM1_Init 2 */
  HAL_TIM_MspPostInit(&htim1);

}

/**
  * @brief GPIO Initialization Function
  * @param None
  * @retval None
  */
static void MX_GPIO_Init(void)
{
  GPIO_InitTypeDef GPIO_InitStruct = {0};
  /* USER CODE BEGIN MX_GPIO_Init_1 */

  /* USER CODE END MX_GPIO_Init_1 */

  /* GPIO Ports Clock Enable */
  __HAL_RCC_GPIOC_CLK_ENABLE();
  __HAL_RCC_GPIOB_CLK_ENABLE();
  __HAL_RCC_GPIOA_CLK_ENABLE();

  /*Configure GPIO pin Output Level */
  HAL_GPIO_WritePin(DISP_DCX_SEL_GPIO_Port, DISP_DCX_SEL_Pin, GPIO_PIN_RESET);

  /*Configure GPIO pin Output Level */
  HAL_GPIO_WritePin(DISP_CS_GPIO_Port, DISP_CS_Pin, GPIO_PIN_SET);

  /*Configure GPIO pin : DISP_DCX_SEL_Pin */
  GPIO_InitStruct.Pin = DISP_DCX_SEL_Pin;
  GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  HAL_GPIO_Init(DISP_DCX_SEL_GPIO_Port, &GPIO_InitStruct);

  /*Configure GPIO pin : DISP_CS_Pin */
  GPIO_InitStruct.Pin = DISP_CS_Pin;
  GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStruct.Pull = GPIO_PULLUP;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  HAL_GPIO_Init(DISP_CS_GPIO_Port, &GPIO_InitStruct);

  /* USER CODE BEGIN MX_GPIO_Init_2 */

  /* USER CODE END MX_GPIO_Init_2 */
}

/* USER CODE BEGIN 4 */
void TIM2_IRQHandler(void)
{
    if (TIM2->SR & TIM_SR_UIF)
    {
        TIM2->SR = ~TIM_SR_UIF;    /* clear the flag, or the ISR re-fires forever */
        Game_Tick();
    }
}
/* USER CODE END 4 */

 /* MPU Configuration */

void MPU_Config(void)
{
  MPU_Region_InitTypeDef MPU_InitStruct = {0};
  MPU_Attributes_InitTypeDef MPU_AttributesInit = {0};

  /* Disables the MPU */
  HAL_MPU_Disable();

  /** Initializes and configures the Region 0 and the memory to be protected
  */
  MPU_InitStruct.Enable = MPU_REGION_ENABLE;
  MPU_InitStruct.Number = MPU_REGION_NUMBER0;
  MPU_InitStruct.BaseAddress = 0x08FFF000;
  MPU_InitStruct.LimitAddress = 0x08FFFFFF;
  MPU_InitStruct.AttributesIndex = MPU_ATTRIBUTES_NUMBER0;
  MPU_InitStruct.AccessPermission = MPU_REGION_ALL_RO;
  MPU_InitStruct.DisableExec = MPU_INSTRUCTION_ACCESS_DISABLE;
  MPU_InitStruct.IsShareable = MPU_ACCESS_NOT_SHAREABLE;

  HAL_MPU_ConfigRegion(&MPU_InitStruct);

  /** Initializes and configures the Attribute 0 and the memory to be protected
  */
  MPU_AttributesInit.Number = MPU_ATTRIBUTES_NUMBER0;
  MPU_AttributesInit.Attributes = INNER_OUTER(MPU_NOT_CACHEABLE);

  HAL_MPU_ConfigMemoryAttributes(&MPU_AttributesInit);
  /* Enables the MPU */
  HAL_MPU_Enable(MPU_PRIVILEGED_DEFAULT);

}

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */