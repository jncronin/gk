#include <stm32mp2xx.h>
#include "pins.h"
#include "debounce.h"
#include "_gk_proccreate.h"
#include "i2c.h"
#include "clocks.h"
#include "adc.h"
#include "lsm.h"
#include "guard.h"
#include "logger.h"

#include <cmath>

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"

#include "ctp.h"
#include "oled.h"

#include "interface/cm33_data.h"

__attribute__((section(".sram1"))) cm33_data_userspace d;
__attribute__((section(".sram2_header"))) cm33_data_kernel dk;

const pin BTN_MCU_VOLUP { GPIOH, 2 };
const pin BTN_MCU_VOLDOWN { GPIOJ, 0 };
const pin BTN_MCU_RB_mainboard { GPIOB, 10 };
const pin BTN_MCU_LB_mainboard { GPIOB, 0 };

const uint32_t rb_size = 256;
__attribute__((section(".sram2"))) volatile uint32_t rb[rb_size];

uint32_t adc_vals[5];
uint16_t extadc_vals[8];
int lsm_ret = 0;
unsigned int ioexp_keystate = 0xffffffffU;  // default is all non-pressed
int ioexp_fail = 0;     // count of number of times ioexp could not be read.  Stop trying if > 16 in a row.

volatile bool ticked = false;
static bool use_extadc = false;
static void tick();

static float mouse_dx = 0.0f;
static float mouse_dy = 0.0f;
static const float mouse_max_1s = 512.0f;
static const int tick_freq = 200;
static const float mouse_scale_per_tick = mouse_max_1s / (float)tick_freq / 32768.0f;
static const int mouse_freq = 25;
static const int mouse_ticks = tick_freq / mouse_freq;

TaskHandle_t task_readsensors = nullptr;
SemaphoreHandle_t m_i2c1 = nullptr;

void send_message(uint32_t msg);

class ioexp_pin
{
    public:
        unsigned int v;
        ioexp_pin(unsigned int _v) : v(_v) {}
        bool value() const
        {
            if(ioexp_keystate & v)
                return true;
            else
                return false;
        }
};

/* This maps a pair of joystick axes (X,Y) to a digital 8-way stick


    There is a circular deadzone in the middle.  Then we divide up the outer
    region into 8 segments: UP, UP/RIGHT, RIGHT etc
    Each segment is 45 degrees so the dividing lines are at 22.5, 67.5 etc degrees.

    The result is then passed through a debouncer (joy_pin) below.
*/
class digi_joy
{
    public:
        const int16_t *x, *y;
        int16_t deadzone;
        float dz_sq;
        float dist;
        float ang;
        unsigned int btns = 0U; // L, R, U, D
        static const unsigned int left = 1U << 0;
        static const unsigned int right = 1U << 1;
        static const unsigned int up = 1U << 2;
        static const unsigned int down = 1U << 3;
        bool no_diagonals = false;

        digi_joy(const int16_t *_x, const int16_t *_y, int16_t _deadzone = 8000) :
            x(_x), y(_y)
        {
            set_deadzone(_deadzone);
        }

        void set_deadzone(int16_t _deadzone)
        {
            deadzone = _deadzone;
            dz_sq = (float)(int)_deadzone * (float)(int)_deadzone;
        }

        void tick()
        {
            auto cx = (float)(int)*x;
            auto cy = (float)(int)*y;

            dist = cx * cx + cy * cy;
            if(dist < dz_sq)
            {
                btns = 0;
                return;
            }

            // up is encoded as negative y, left as negative x - correct for this for typical
            //  cartesian coordinates
            ang = std::atan2(-cy, cx);

            // check all angles
            if(!no_diagonals)
            {
                // check all 8 possible directions
                if(ang > (float)M_PI * 7.0f / 8.0f)
                {
                    btns = left;
                }
                else if(ang > (float)M_PI * 5.0f / 8.0f)
                {
                    btns = left | up;
                }
                else if(ang > (float)M_PI * 3.0f / 8.0f)
                {
                    btns = up;
                }
                else if(ang > (float)M_PI * 1.0f / 8.0f)
                {
                    btns = right | up;
                }
                else if(ang > (float)M_PI * -1.0f / 8.0f)
                {
                    btns = right;
                }
                else if(ang > (float)M_PI * -3.0f / 8.0f)
                {
                    btns = right | down;
                }
                else if(ang > (float)M_PI * -5.0f / 8.0f)
                {
                    btns = down;
                }
                else if(ang > (float)M_PI * -7.0f / 8.0f)
                {
                    btns = left | down;
                }
                else
                {
                    btns = left;
                }
            }
            else
            {
                // just check up/down/left/right i.e. 90 degree segments
                if(ang > (float)M_PI * 3.0f / 4.0f)
                {
                    btns = left;
                }
                else if(ang > (float)M_PI * 1.0f / 4.0f)
                {
                    btns = up;
                }
                else if(ang > (float)M_PI * -1.0f / 4.0f)
                {
                    btns = right;
                }
                else if(ang > (float)M_PI * -3.0f / 4.0f)
                {
                    btns = down;
                }
                else
                {
                    btns = left;
                }
            }
        }
};

class joy_pin
{
    public:
        const digi_joy &dj;
        unsigned int btn;

        joy_pin(const digi_joy &_dj, unsigned int _btn) : dj(_dj), btn(_btn) {}

        bool value() const
        {
            // pretend to be an active low output
            if(dj.btns & btn)
            {
                return false;
            }
            else
            {
                return true;
            }
        }
};

class throttle_detent
{
    protected:
        int last_val = 0;
        int ndetents = 0;

    public:
        int set_detents(int _ndetents)
        {
            ndetents = _ndetents;
            return 0;
        }

        int val_to_detent(int v)
        {
            /* For an example of 4 detents, we have detents centred on the following:
                0, 33, 66, 100
                
                The detent width is 100/(n-1) i.e. 33
                The 3 dividing lines are 16.6, 50, 83.3

                val to detent mapping therefore requires a shift:
                    (v + (detent_width / 2)) / detent_width
            */

            auto dwidth = 65536 / (ndetents - 1);
            return ((v + 32768) + dwidth / 2) / dwidth;
        }

        void tick(int new_val)
        {
            // register motion if we've moved a small amount from the last
            if(std::abs(last_val - new_val) < 1024)
                return;
            last_val = new_val;

            if(ndetents == 0)
                return;

            auto detent = val_to_detent(last_val);
            send_message(CM33_DK_MSG_PRESS | (GK_THROTTLE_DETENT_0 + detent));
            send_message(CM33_DK_MSG_RELEASE | (GK_THROTTLE_DETENT_0 + detent));
        }
};

const ioexp_pin BTN_MCU_A(1U << 0);
const ioexp_pin BTN_MCU_B(1U << 1);
const ioexp_pin BTN_MCU_X(1U << 2);
const ioexp_pin BTN_MCU_Y(1U << 3);
const ioexp_pin BTN_MCU_U(1U << 4);
const ioexp_pin BTN_MCU_D(1U << 5);
const ioexp_pin BTN_MCU_L(1U << 6);
const ioexp_pin BTN_MCU_R(1U << 7);
const ioexp_pin BTN_MCU_START(1U << 8);
const ioexp_pin BTN_MCU_SELECT(1U << 9);
const ioexp_pin BTN_MCU_LT(1U << 10);
const ioexp_pin BTN_MCU_RT(1U << 11);
const ioexp_pin BTN_MCU_JOY_A(1U << 12);
const ioexp_pin BTN_MCU_JOY_B(1U << 13);
const ioexp_pin BTN_MCU_MENU(1U << 14);

digi_joy dj_A((const int16_t *)&d.joy_a.x,
    (const int16_t *)&d.joy_a.y);
digi_joy dj_B((const int16_t *)&d.joy_b.x,
    (const int16_t *)&d.joy_b.y);
digi_joy dj_TILT((const int16_t *)&d.joy_tilt.x,
    (const int16_t *)&d.joy_tilt.y, 12000);

throttle_detent td;

const joy_pin JOY_A_LEFT(dj_A, digi_joy::left);
const joy_pin JOY_A_RIGHT(dj_A, digi_joy::right);
const joy_pin JOY_A_UP(dj_A, digi_joy::up);
const joy_pin JOY_A_DOWN(dj_A, digi_joy::down);

const joy_pin JOY_B_LEFT(dj_B, digi_joy::left);
const joy_pin JOY_B_RIGHT(dj_B, digi_joy::right);
const joy_pin JOY_B_UP(dj_B, digi_joy::up);
const joy_pin JOY_B_DOWN(dj_B, digi_joy::down);

const joy_pin JOY_TILT_LEFT(dj_TILT, digi_joy::left);
const joy_pin JOY_TILT_RIGHT(dj_TILT, digi_joy::right);
const joy_pin JOY_TILT_UP(dj_TILT, digi_joy::down);        // invert tilt for typical flight stick orientation
const joy_pin JOY_TILT_DOWN(dj_TILT, digi_joy::up);

Debounce db_VOLUP(BTN_MCU_VOLUP, GK_KEYVOLUP);
Debounce db_VOLDOWN(BTN_MCU_VOLDOWN, GK_KEYVOLDOWN);
Debounce db_LB_mainboard(BTN_MCU_LB_mainboard, GK_KEYLB);
Debounce db_RB_mainboard(BTN_MCU_RB_mainboard, GK_KEYRB);
Debounce db_A(BTN_MCU_A, GK_KEYA);
Debounce db_B(BTN_MCU_B, GK_KEYB);
Debounce db_X(BTN_MCU_X, GK_KEYX);
Debounce db_Y(BTN_MCU_Y, GK_KEYY);
Debounce db_U(BTN_MCU_U, GK_KEYUP);
Debounce db_D(BTN_MCU_D, GK_KEYDOWN);
Debounce db_L(BTN_MCU_L, GK_KEYLEFT);
Debounce db_R(BTN_MCU_R, GK_KEYRIGHT);
Debounce db_SELECT(BTN_MCU_SELECT, GK_KEYSELECT);
Debounce db_START(BTN_MCU_START, GK_KEYSTART);
Debounce db_LT(BTN_MCU_LT, GK_KEYLT);
Debounce db_RT(BTN_MCU_RT, GK_KEYRT);
Debounce db_LB_controls(BTN_MCU_LT, GK_KEYLB);
Debounce db_RB_controls(BTN_MCU_RT, GK_KEYRB);
Debounce db_JOYBTNA(BTN_MCU_JOY_A, GK_KEYJOY);
Debounce db_JOYBTNB(BTN_MCU_JOY_B, GK_KEYJOYB);
Debounce db_MENU(BTN_MCU_MENU, GK_KEYMENU);
Debounce db_JOY_A_LEFT(JOY_A_LEFT, GK_KEYJOYDIGILEFT);
Debounce db_JOY_A_RIGHT(JOY_A_RIGHT, GK_KEYJOYDIGIRIGHT);
Debounce db_JOY_A_UP(JOY_A_UP, GK_KEYJOYDIGIUP);
Debounce db_JOY_A_DOWN(JOY_A_DOWN, GK_KEYJOYDIGIDOWN);
Debounce db_JOY_B_LEFT(JOY_B_LEFT, GK_KEYJOYBDIGILEFT);
Debounce db_JOY_B_RIGHT(JOY_B_RIGHT, GK_KEYJOYBDIGIRIGHT);
Debounce db_JOY_B_UP(JOY_B_UP, GK_KEYJOYBDIGIUP);
Debounce db_JOY_B_DOWN(JOY_B_DOWN, GK_KEYJOYBDIGIDOWN);
Debounce db_JOY_TILT_LEFT(JOY_TILT_LEFT, GK_KEYTILTLEFT);
Debounce db_JOY_TILT_RIGHT(JOY_TILT_RIGHT, GK_KEYTILTRIGHT);
Debounce db_JOY_TILT_UP(JOY_TILT_UP, GK_KEYTILTUP);
Debounce db_JOY_TILT_DOWN(JOY_TILT_DOWN, GK_KEYTILTDOWN);

static void readsensors_task(void *);

int main()
{
    // load defaults
    dk.cr = 0;
    dk.sr = 0;
    dk.joy_a_calib.left = -32767;
    dk.joy_a_calib.right = 32767;
    dk.joy_a_calib.top = 32767;
    dk.joy_a_calib.bottom = -32767;
    dk.joy_a_calib.middle_x = 0;
    dk.joy_a_calib.middle_y = 0;
    dk.joy_a_calib.analog_dz = 1000;
    dk.joy_a_calib.digital_dz = 12000;
    dk.joy_b_calib.left = -32767;
    dk.joy_b_calib.right = 32767;
    dk.joy_b_calib.top = 32767;
    dk.joy_b_calib.bottom = -32767;
    dk.joy_b_calib.middle_x = 0;
    dk.joy_b_calib.middle_y = 0;
    dk.joy_b_calib.analog_dz = 1000;
    dk.joy_b_calib.digital_dz = 12000;
    dk.throttle_calib.left = -32767;
    dk.throttle_calib.right = 32767;
    dk.throttle_calib.top = 32767;
    dk.throttle_calib.bottom = -32767;
    dk.throttle_calib.middle_x = 0;
    dk.throttle_calib.middle_y = 0;
    dk.throttle_calib.analog_dz = 0;
    dk.throttle_calib.digital_dz = 0;
    dk.tilt_calib.left = -32767;
    dk.tilt_calib.right = 32767;
    dk.tilt_calib.top = 32767;
    dk.tilt_calib.bottom = -32767;
    dk.tilt_calib.middle_x = 0;
    dk.tilt_calib.middle_y = 0;
    dk.tilt_calib.analog_dz = 1000;
    dk.tilt_calib.digital_dz = 12000;
    dk.rb_r_ptr = 0;
    dk.rb_w_ptr = 0;
    dk.rb_size = rb_size;
    dk.rb_paddr = (uint32_t)(uintptr_t)rb;

    init_i2c();
    init_adc();
    init_lsm();

    // Timer
    RCC->TIM6CFGR |= RCC_TIM6CFGR_TIM6EN;
    RCC->TIM6CFGR &= ~RCC_TIM6CFGR_TIM6RST;
    (void)RCC->TIM6CFGR;

    // TIM6 clocks at 200 MHz, prescale to 5 MHz, then divide 25000 to get 200 Hz tick
    TIM6->CR1 = 0;
    TIM6->CR2 = 0;
    TIM6->SMCR = 0;
    TIM6->DIER = TIM_DIER_UIE;
    TIM6->CCMR1 = 0;
    TIM6->CCMR2 = 0;
    TIM6->CCMR3 = 0;
    TIM6->PSC = 40 - 1;
    TIM6->ARR = 24999;
    TIM6->CNT = 0;
    TIM6->CR1 = TIM_CR1_CEN;

    // report we are awake
    dk.sr = dk.sr | CM33_DK_SR_OUTPUT_ENABLE | CM33_DK_SR_READY;
    __SEV();

    NVIC_SetPriority(TIM6_IRQn, 8);     // check this - we have 4 priority bits
    NVIC_EnableIRQ(TIM6_IRQn);
    __enable_irq();

    init_oled();

    m_i2c1 = xSemaphoreCreateMutex();

    xTaskCreate(readsensors_task, "sensors", 2048, nullptr, configMAX_PRIORITIES - 1,
        &task_readsensors);

    init_ctp();

    vTaskStartScheduler();
    while(true);

/*
    while(true)
    {
        __WFI();
        if(ticked)
        {
            tick();
        }
    } */
}

void readsensors_task(void *)
{
    while(true)
    {
        init_extadc();

        if(ulTaskNotifyTake(pdTRUE, portMAX_DELAY))
        {
            tick();
        }
    }
}

void send_message(uint32_t msg)
{
    UninterruptibleGuard ug;
    auto new_w_ptr = dk.rb_w_ptr + 1;
    if(new_w_ptr >= dk.rb_size)
        new_w_ptr = 0;
    if(new_w_ptr == dk.rb_r_ptr)
    {
        // out of space
        dk.sr = dk.sr | CM33_DK_SR_OVERFLOW;
        return;
    }
    rb[dk.rb_w_ptr] = msg;
    dk.rb_w_ptr = new_w_ptr;
}

template <class T> void db_tick(T &db, const char *dbg = nullptr)
{
    auto ret = db.tick();
    auto v = db.get_val();
    if(ret & pin_state::StableHigh)
    {
        d.keystate = d.keystate & ~(1U << v);
    }
    else if(ret & pin_state::StableLow)
    {
        d.keystate = d.keystate | (1U << v);
    }
    if(ret & pin_state::NewStableState)
    {
        if(ret & pin_state::StableHigh)
        {
            if(dbg) klog("Release: %s\n", dbg);
            send_message(CM33_DK_MSG_RELEASE| v);
        }
        else if(ret & pin_state::StableLow)
        {
            if(dbg) klog("Press: %s\n", dbg);
            send_message(CM33_DK_MSG_PRESS | v);
        }
    }
    if(ret & pin_state::StableLow)
    {
        if(ret & pin_state::LongPress)
        {
            if(dbg) klog("LongPress: %s\n", dbg);
            send_message(CM33_DK_MSG_LONGPRESS | v);
        }
        if(ret & pin_state::Repeat)
        {
            if(dbg) klog("Repeat: %s\n", dbg);
            send_message(CM33_DK_MSG_REPEAT | v);
        }
    }
} 

static int16_t joy_scale(uint32_t input, bool invert)
{
    int32_t i_input = (int32_t)input;
    i_input -= 8192;
    if(invert) i_input = -i_input;
    i_input *= 4;

    if(i_input < -32768) i_input = -32768;
    if(i_input > 32767) i_input = 32767;

    return (int16_t)i_input;
}

static int16_t extadc_joy_scale(uint32_t input, bool invert)
{
    // extadc provides 0-65535 16-bit already
    int32_t i_input = (int32_t)input;
    i_input -= 32768;
    if(invert) i_input = -i_input;

    if(i_input < -32768) i_input = -32768;
    if(i_input > 32767) i_input = 32767;

    return (int16_t)i_input;
}

static int16_t joy_apply_calibration(int16_t in, 
    int16_t left, int16_t middle, int16_t right)
{
    // scale "in" to either between [left, middle] or [middle, right] such that left = -32768 and right = 32767
    if(in <= left)
        return -32768;
    else if(in == middle)
        return 0;
    else if(in >= right)
        return 32767;
    else
    {
        int32_t res;
        if(in < middle)
        {
            // scale [left, middle] to [-32767, 0]
            res = (int32_t)((float)(in - left) / (float)(middle - left) * 32767.0f - 32767.0f);
        }
        else
        {
            // scale [middle, right] to [0, 32767]
            res = (int32_t)((float)(in - middle) / (float)(right - middle) * 32767.0f);
        }
        if(res < -32768) res = -32768;
        if(res > 32767) res = 32767;
        return res;
    }
}

static void joy_apply_calibration(const volatile cm33_joystick *in,
    volatile cm33_joystick *out,
    const volatile cm33_joy_calib *calib = nullptr,
    bool squircle = false)
{
    out->res0 = 0;
    out->res1 = 0;
    if(!calib)
    {
        out->x = in->x;
        out->y = in->y;
        return;
    }

    auto x = joy_apply_calibration(in->x, calib->left, calib->middle_x, calib->right);
    auto y = joy_apply_calibration(in->y, calib->bottom, calib->middle_y, calib->top);

    if(squircle)
    {
        auto u = (float)x / 32768.0f;
        auto v = (float)y / 32768.0f;

        if(u > 1.0f) u = 1.0f;
        if(u < -1.0f) u = -1.0f;
        if(v > 1.0f) v = 1.0f;
        if(v < -1.0f) v = -1.0f;

        // https://squircular.blogspot.com/2015/09/mapping-circle-to-square.html

        // handle case where u2 + v2 > 1, which translates to a sqrt of negative number
        auto x2_a = 2.0f + 2.0f * u * (float)M_SQRT2 + u * u - v * v;
        auto x2_b = 2.0f - 2.0f * u * (float)M_SQRT2 + u * u - v * v;
        if(x2_a < 0.0f) x2_a = 0.0f;
        if(x2_b < 0.0f) x2_b = 0.0f;
        auto x2 = (int)((0.5f * std::sqrt(x2_a) - 0.5f * std::sqrt(x2_b)) * 32767.0f);

        auto y2_a = 2.0f + 2.0f * v * (float)M_SQRT2 - u * u + v * v;
        auto y2_b = 2.0f - 2.0f * v * (float)M_SQRT2 - u * u + v * v;
        if(y2_a < 0.0f) y2_a = 0.0f;
        if(y2_b < 0.0f) y2_b = 0.0f;
        auto y2 = (int)((0.5f * std::sqrt(y2_a) - 0.5f * std::sqrt(y2_b)) * 32767.0f);

        if(x2 > 32767) x2 = 32767;
        if(x2 < -32767) x2 = -32767;
        if(y2 > 32767) y2 = 32767;
        if(y2 < -32767) y2 = -32767;


        x = x2;
        y = y2;
    }

    // apply analog deadzone
    if(calib->analog_dz)
    {
        auto xsq = (int)x * (int)x;
        auto ysq = (int)y * (int)y;
        auto dzsq = (int)calib->analog_dz * (int)calib->analog_dz;

        if((xsq + ysq) < dzsq)
        {
            x = 0;
            y = 0;
        }
    }

    out->x = x;
    out->y = y;
}

static void joystick_tick()
{
    /* map joystick axes from raw adc to something interpretable by SDL and
        others

        JOY A X : adc_vals[0] left = 0, right = 16k
        JOY A Y : adc_vals[1] up = 16k, down = 0
        JOY B X : adc_vals[3] left = 0, right = 16k (actually about 12k - problem with switch itself)
        JOY B Y : adc_vals[2] up = 0, down = 16k

        scale to:
            X: left = -32k, right = +32k
            Y: down = -32k, up = +32k

        Add dead zone in the middle of 8k (after scaling and calibration), then pass through a debouncer for digital inputs */
    
    if(use_extadc)
    {
        d.joy_a_raw.x = extadc_joy_scale(extadc_vals[2], false);
        d.joy_a_raw.y = extadc_joy_scale(extadc_vals[3], true);
        d.joy_b_raw.x = extadc_joy_scale(extadc_vals[5], false);
        d.joy_b_raw.y = extadc_joy_scale(extadc_vals[4], false);
        d.trig_raw.x = extadc_joy_scale(extadc_vals[0], false);
        d.trig_raw.y = extadc_joy_scale(extadc_vals[1], false);
    }
    else
    {
        d.joy_a_raw.x = joy_scale(adc_vals[0] & 0x3fffu, false);
        d.joy_a_raw.y = joy_scale(adc_vals[1] & 0x3fffu, true);
        d.joy_b_raw.x = joy_scale(adc_vals[3] & 0x3fffu, false);
        d.joy_b_raw.y = joy_scale(adc_vals[2] & 0x3fffu, false);
        d.trig_raw.x = 0;
        d.trig_raw.y = 0;
    }
    d.throttle_raw.x = 8192;
    d.throttle_raw.y = joy_scale(adc_vals[4] & 0x3fffu, false);

    joy_apply_calibration(&d.joy_a_raw, &d.joy_a, &dk.joy_a_calib, true);
    joy_apply_calibration(&d.joy_b_raw, &d.joy_b, &dk.joy_b_calib, true);
    joy_apply_calibration(&d.throttle_raw, &d.throttle, &dk.throttle_calib);

    dj_A.tick();
    dj_B.tick();
    dj_TILT.tick();
}

static void tick()
{
    // handle any commands
    if(dk.cr)
    {
        switch(dk.cr)
        {
            case CM33_DK_CMD_TILT_ENABLE:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr | CM33_DK_SR_TILT_ENABLE;
                }
                break;
            case CM33_DK_CMD_TILT_DISABLE:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr & ~CM33_DK_SR_TILT_ENABLE;
                }
                break;
            case CM33_DK_CMD_TOUCH_ENABLE:
                {
                    ctp_enable();
                }
                break;
            case CM33_DK_CMD_TOUCH_DISABLE:
                {
                    ctp_disable();
                }
                break;
            case CM33_DK_CMD_SET_LEFT_STICK_MOUSE:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr | CM33_DK_SR_LEFT_STICK_MOUSE;
                }
                break;
            case CM33_DK_CMD_CLEAR_LEFT_STICK_MOUSE:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr & ~CM33_DK_SR_LEFT_STICK_MOUSE;
                }
                break;
            case CM33_DK_CMD_SET_RIGHT_STICK_MOUSE:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr | CM33_DK_SR_RIGHT_STICK_MOUSE;
                }
                break;
            case CM33_DK_CMD_CLEAR_RIGHT_STICK_MOUSE:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr & ~CM33_DK_SR_RIGHT_STICK_MOUSE;
                }
                break;
            case CM33_DK_CMD_SET_TILT_STICK_MOUSE:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr | CM33_DK_SR_TILT_STICK_MOUSE;
                }
                break;
            case CM33_DK_CMD_CLEAR_TILT_STICK_MOUSE:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr & ~CM33_DK_SR_TILT_STICK_MOUSE;
                }
                break;
            case CM33_DK_CMD_SET_THROTTLE_STICK_MOUSE:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr | CM33_DK_SR_THROTTLE_STICK_MOUSE;
                }
                break;
            case CM33_DK_CMD_CLEAR_THROTTLE_STICK_MOUSE:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr & ~CM33_DK_SR_THROTTLE_STICK_MOUSE;
                }
                break;
            case CM33_DK_CMD_LEFT_STICK_8WAY:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr & ~CM33_DK_SR_LEFT_STICK_4WAY;
                }
                break;
            case CM33_DK_CMD_LEFT_STICK_4WAY:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr | CM33_DK_SR_LEFT_STICK_4WAY;
                }
                break;
            case CM33_DK_CMD_RIGHT_STICK_8WAY:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr & ~CM33_DK_SR_RIGHT_STICK_4WAY;
                }
                break;
            case CM33_DK_CMD_RIGHT_STICK_4WAY:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr | CM33_DK_SR_RIGHT_STICK_4WAY;
                }
                break;
            case CM33_DK_CMD_TILT_STICK_8WAY:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr & ~CM33_DK_SR_TILT_STICK_4WAY;
                }
                break;
            case CM33_DK_CMD_TILT_STICK_4WAY:
                {
                    UninterruptibleGuard ug;
                    dk.sr = dk.sr | CM33_DK_SR_TILT_STICK_4WAY;
                }
                break;
            case CM33_DK_CMD_OLED_ENABLE:
                oled_enable(1);
                break;
            case CM33_DK_CMD_OLED_DISABLE:
                oled_enable(0);
                break;
        }

        if(dk.cr & CM33_DK_CMD_OLED_SETBRIGHTNESS)
        {
            auto bval = dk.cr & ~CM33_DK_CMD_OLED_SETBRIGHTNESS;
            //klog("oled: set brightness %u\n", bval);
            oled_brightness(bval);
        }

        if(dk.cr >= CM33_DK_CMD_THROTTLE_STICK_DETENT &&
            dk.cr <= CM33_DK_CMD_THROTTLE_STICK_DETENT_END)
        {
            auto new_detent = dk.cr - CM33_DK_CMD_THROTTLE_STICK_DETENT;
            dk.sr = (dk.sr & ~CM33_DK_SR_THROTTLE_STICK_DETENT_MASK) |
                (new_detent << CM33_DK_SR_THROTTLE_STICK_DETENT_SHIFT);
        }
        dk.cr = 0;

        __SEV();
    }

    uint8_t ioexp_vals[2];
    auto &i2c1 = i2c(1);
    xSemaphoreTake(m_i2c1, portMAX_DELAY);
    if(ioexp_fail < 16)
    {
        if(i2c1.RegisterRead(0x20, (uint8_t)0, ioexp_vals, 2) == 2)
        {
            // catch debug version with no buttons
            if(ioexp_vals[0] || (ioexp_vals[1] & 0x7f))
            {
                ioexp_keystate = (unsigned int)ioexp_vals[0] |
                    (((unsigned int)ioexp_vals[1]) << 8);
            }
            if(ioexp_fail)
                ioexp_fail = 0;
        }
        else
        {
            ioexp_fail++;
        }
    }
    xSemaphoreGive(m_i2c1);

    use_extadc = extadc_poll() == 0;
    {
        UninterruptibleGuard ug;
        if(use_extadc)
            dk.sr |= CM33_DK_SR_ANALOG_TRIGGERS;
        else
            dk.sr &= ~CM33_DK_SR_ANALOG_TRIGGERS;
    }

    uint32_t sr;
    {
        UninterruptibleGuard ug;
        sr = dk.sr;
    }

    // set 4/8 way digital debounce
    dj_A.no_diagonals = (sr & CM33_DK_SR_LEFT_STICK_4WAY) != 0;
    dj_B.no_diagonals = (sr & CM33_DK_SR_RIGHT_STICK_4WAY) != 0;
    dj_TILT.no_diagonals = (sr & CM33_DK_SR_TILT_STICK_4WAY) != 0;

    joystick_tick();


    if(sr & CM33_DK_SR_TILT_ENABLE)
    {
        lsm_ret = lsm_poll();
        if(lsm_ret == 0)
        {
            /* convert lsm filtered axes to a joystick
                "pitch" is -ve left/+ve right
                "roll" is +ve look up (i.e. stick down), -ve look down
            */
            d.tilt_raw.x = (int16_t)std::round(d.pitch * 100.0f);
            d.tilt_raw.y = (int16_t)std::round(-d.roll * 100.0f);

            joy_apply_calibration(&d.tilt_raw, &d.joy_tilt, &dk.tilt_calib, false);
        }
    }
    else
    {
        lsm_disable();
    }

    /* Apply digital joystick deadzone, if changed */
    if(dk.joy_a_calib.digital_dz != dj_A.deadzone)
        dj_A.set_deadzone(dk.joy_a_calib.digital_dz);
    if(dk.joy_b_calib.digital_dz != dj_B.deadzone)
        dj_B.set_deadzone(dk.joy_b_calib.digital_dz);
    if(dk.tilt_calib.digital_dz != dj_TILT.deadzone)
        dj_TILT.set_deadzone(dk.tilt_calib.digital_dz);

    db_tick(db_VOLUP);
    db_tick(db_VOLDOWN);
    db_tick(db_A);
    db_tick(db_B);
    db_tick(db_X);
    db_tick(db_Y);
    db_tick(db_U);
    db_tick(db_D);
    db_tick(db_L);
    db_tick(db_R);
    db_tick(db_SELECT);
    db_tick(db_START);
    if(use_extadc)
    {
        db_tick(db_LB_controls);
        db_tick(db_RB_controls);
        // TODO: digital input on throttle pins
    }
    else
    {
        db_tick(db_LB_mainboard);
        db_tick(db_RB_mainboard);
        db_tick(db_LT);
        db_tick(db_RT);
    }
    db_tick(db_JOYBTNA);
    db_tick(db_JOYBTNB);
    db_tick(db_MENU);
    db_tick(db_JOY_A_LEFT);
    db_tick(db_JOY_A_RIGHT);
    db_tick(db_JOY_A_UP);
    db_tick(db_JOY_A_DOWN);
    db_tick(db_JOY_B_LEFT);
    db_tick(db_JOY_B_RIGHT);
    db_tick(db_JOY_B_UP);
    db_tick(db_JOY_B_DOWN);

    if(sr & CM33_DK_SR_TILT_ENABLE)
    {
        db_tick(db_JOY_TILT_LEFT);
        db_tick(db_JOY_TILT_RIGHT);
        db_tick(db_JOY_TILT_UP);
        db_tick(db_JOY_TILT_DOWN);
    }

    if(sr & CM33_DK_SR_LEFT_STICK_MOUSE)
    {
        mouse_dx += (float)d.joy_a.x * mouse_scale_per_tick;
        mouse_dy += (float)d.joy_a.y * mouse_scale_per_tick;
    }
    if(sr & CM33_DK_SR_RIGHT_STICK_MOUSE)
    {
        mouse_dx += (float)d.joy_b.x * mouse_scale_per_tick;
        mouse_dy += (float)d.joy_b.y * mouse_scale_per_tick;
    }
    if(sr & CM33_DK_SR_TILT_STICK_MOUSE)
    {
        mouse_dx += (float)d.joy_tilt.x * mouse_scale_per_tick;
        mouse_dy += (float)d.joy_tilt.y * mouse_scale_per_tick;
    }
    if(sr & CM33_DK_SR_THROTTLE_STICK_MOUSE)
    {
        mouse_dx += (float)d.throttle.x * mouse_scale_per_tick;
        mouse_dy += (float)d.throttle.y * mouse_scale_per_tick;
    }
    if(sr & (CM33_DK_SR_LEFT_STICK_MOUSE |
                CM33_DK_SR_RIGHT_STICK_MOUSE |
                CM33_DK_SR_TILT_STICK_MOUSE |
                CM33_DK_SR_THROTTLE_STICK_MOUSE))
    {
        static int cur_mouse_tick = 0;
        cur_mouse_tick++;
        if(cur_mouse_tick >= mouse_ticks)
        {
            if(mouse_dx != 0.0f || mouse_dy != 0.0f)
            {
                // report
                send_message(CM33_DK_MSG_MOUSEMOVE | ((int)mouse_dx & 1023) | (((int)mouse_dy & 1023) << 10));
            }

            cur_mouse_tick = 0;
            mouse_dx = 0.0f;
            mouse_dy = 0.0f;
        }
    }
    else
    {
        mouse_dx = 0.0f;
        mouse_dy = 0.0f;
    }

    /* Throttle detent */
    static unsigned int ndetents = 0;
    auto new_detent = (dk.sr & CM33_DK_SR_THROTTLE_STICK_DETENT_MASK) >>
        CM33_DK_SR_THROTTLE_STICK_DETENT_SHIFT;
    if(ndetents != new_detent)
    {
        td.set_detents(new_detent);

        ndetents = new_detent;
    }
    if(ndetents)
    {
        td.tick(d.throttle.y);
    }

    UninterruptibleGuard ug;
    if(dk.rb_r_ptr != dk.rb_w_ptr)
    {
        __SEV();
    }
}

extern "C" void TIM6_IRQHandler()
{
    BaseType_t hpt = pdFALSE;
    clock_tick();
    if(task_readsensors)
    {
        vTaskNotifyGiveFromISR(task_readsensors, &hpt);
    }
    TIM6->SR = 0;

    portYIELD_FROM_ISR(hpt);
    __DMB();
}

// called when an unhandled exception occurs.  Signals the CA35 to restart the core.
extern "C" void FailHandler()
{
    dk.sr = dk.sr | CM33_DK_SR_FAIL;
    __SEV();
    while(true)
    {
        __WFI();
    }
}

extern "C" void vApplicationIdleHook()
{
    __WFI();
}

// include for LTO purposes - not called
ssize_t log_fwrite(const void *buf, size_t count)
{
    return (ssize_t)count;
}
