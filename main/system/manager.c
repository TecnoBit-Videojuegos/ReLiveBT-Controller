/*
 * Copyright (c) 2019-2024, Jacques Gagnon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/ringbuf.h>
#include <esp_partition.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <math.h>
#include <esp_timer.h>
#include <soc/efuse_reg.h>
#include "driver/gpio.h"
#include "hal/ledc_hal.h"
#include "hal/gpio_hal.h"
#include "driver/ledc.h"
#include "esp_rom_gpio.h"
#include "adapter/adapter.h"
#include "adapter/config.h"
#include "adapter/memory_card.h"
#include "bluetooth/host.h"
#include "bluetooth/hci.h"
#include "wired/wired_bare.h"
#include "tools/util.h"
#include "system/fs.h"
#include "system/led.h"
#include "bare_metal_app_cpu.h"
#include "manager.h"
#include "display_bridge.h"

/* Boton extra: GPIO23 solo en PlayStation (PS1/PS2). En el resto de las
   consolas se usa GPIO0 (boton BOOT original de BlueRetro). */
#ifdef CONFIG_BLUERETRO_SYSTEM_PSX_PS2
#define BOOT_BTN_PIN 23
#else
#define BOOT_BTN_PIN 0
#endif

#define RESET_PIN 14

#define POWER_ON_PIN 13
#define POWER_OFF_PIN 16
#define POWER_SENSE_PIN 39

#define POWER_OFF_ALT_PIN 12

/* En SNES el GPIO18 es el reloj del control 2: el zumbador va en GPIO27 */
#ifdef CONFIG_BLUERETRO_SYSTEM_SNES
#define PIEZO_PIN 27
#else
#define PIEZO_PIN 18
#endif

#define TOUCH_PWR_PIN 21

#define STATUS_LED_PIN 22

#define SENSE_P1_PIN 35
#define SENSE_P2_PIN 36
#define SENSE_P3_PIN 32
#define SENSE_P4_PIN 33

#define SENSE_P1_ALT_PIN 15
#define SENSE_P2_ALT_PIN 34

#define LED_P1_PIN 2
#define LED_P2_PIN 4
#define LED_P3_PIN 12
#define LED_P4_PIN 15

#define INHIBIT_CNT 200

#ifdef CONFIG_BLUERETRO_PS2
/* PS2 fat y slim: GPIO13 va a la linea RESET de la consola (3.3V en reposo,
   0V = boton pulsado). Toque corto: prende o resetea. Mantenido: apaga. */
#define PS2_BTN_SHORT_MS 200
#define PS2_BTN_HOLD_MS 2500
#define PS2_SENSE_TIMEOUT_MS 3000
#endif

typedef void (*sys_mgr_cmd_t)(void);

enum {
    SYS_MGR_BTN_STATE0 = 0,
    SYS_MGR_BTN_STATE1,
    SYS_MGR_BTN_STATE2,
    SYS_MGR_BTN_STATE3,
};

#ifdef CONFIG_BLUERETRO_HW2
static uint8_t sense_list[] = {
    SENSE_P1_PIN, SENSE_P2_PIN, SENSE_P3_PIN, SENSE_P4_PIN
};
#endif
static uint8_t led_list[] = {
    LED_P1_PIN, LED_P2_PIN, LED_P3_PIN, LED_P4_PIN
};
static uint8_t current_pulse_led = LED_P1_PIN;
static uint8_t err_led_pin;
static uint8_t power_off_pin = POWER_OFF_PIN;
static uint8_t led_init_cnt = 1;
static uint16_t port_state = 0;
static RingbufHandle_t cmd_q_hdl = NULL;
static uint32_t chip_package = EFUSE_RD_CHIP_VER_PKG_ESP32D0WDQ6;
static bool factory_reset = false;

/* Ultimo estado de LED enviado por puerto a la pantalla externa (0xFF
   fuerza el envio del primer estado real). Solo se usa cuando el
   sistema activo es la GameCube modificada -- ver set_port_led(). */
#ifdef CONFIG_BLUERETRO_SGC
static uint8_t last_led_state[4] = {0xFF, 0xFF, 0xFF, 0xFF};
#endif

static int32_t sys_mgr_get_power(void);
static int32_t sys_mgr_get_boot_btn(void);
static void sys_mgr_reset(void);
static void sys_mgr_power_on(void);
static void sys_mgr_power_off(void);
static void sys_mgr_inquiry_toggle(void);
static void sys_mgr_factory_reset(void);
static void sys_mgr_deep_sleep(void);
static void sys_mgr_esp_restart(void);
static void sys_mgr_wired_reset(void);

static const sys_mgr_cmd_t sys_mgr_cmds[] = {
    sys_mgr_reset,
    sys_mgr_power_on,
    sys_mgr_power_off,
    sys_mgr_inquiry_toggle,
    sys_mgr_factory_reset,
    sys_mgr_deep_sleep,
    sys_mgr_esp_restart,
    sys_mgr_wired_reset,
};

static inline uint32_t sense_port_is_empty(uint32_t index) {
#ifdef CONFIG_BLUERETRO_HW2
    if (hw_config.ports_sense_input_polarity) {
        return !gpio_get_level(sense_list[index]);
    }
    else {
        return gpio_get_level(sense_list[index]);
    }
#else
    return 1;
#endif
}

static inline void set_power_on(uint32_t state) {
    if (hw_config.power_pin_polarity) {
        gpio_set_level(POWER_ON_PIN, !state);
    }
    else {
        gpio_set_level(POWER_ON_PIN, state);
    }
}

static inline void set_power_off(uint32_t state) {
    if (hw_config.power_pin_polarity) {
        gpio_set_level(power_off_pin, !state);
    }
    else {
        gpio_set_level(power_off_pin, state);
    }
}

static inline void set_reset(uint32_t state) {
    if (hw_config.reset_pin_polarity) {
        gpio_set_level(RESET_PIN, !state);
    }
    else {
        gpio_set_level(RESET_PIN, state);
    }
}

static inline void set_sense_out(uint32_t pin, uint32_t state) {
    if (hw_config.ports_sense_output_polarity) {
        gpio_set_level(pin, !state);
    }
    else {
        gpio_set_level(pin, state);
    }
}

static inline void set_port_led(uint32_t index, uint32_t state) {
    if (state) {
        esp_rom_gpio_connect_out_signal(led_list[index], ledc_periph_signal[LEDC_LOW_SPEED_MODE].sig_out0_idx + LEDC_CHANNEL_1, 0, 0);
    }
    else {
        esp_rom_gpio_connect_out_signal(led_list[index], ledc_periph_signal[LEDC_LOW_SPEED_MODE].sig_out0_idx + LEDC_CHANNEL_2, 0, 0);
    }

    /* Solo notifica al display en la GameCube modificada -- en cualquier
       otro sistema (Genesis, N64, PSX, etc.) esta funcion se comporta
       exactamente igual que antes, sin efecto alguno. */
#ifdef CONFIG_BLUERETRO_SGC
    if (wired_adapter.system_id == GC && index < 4 && last_led_state[index] != (uint8_t)state) {
        last_led_state[index] = (uint8_t)state;
        display_bridge_send_gamepad_status((uint8_t)index, (uint8_t)state);
    }
#endif
}

static inline uint32_t get_port_led_pin(uint32_t index) {
    return led_list[index];
}

static void internal_flag_init(void) {
#ifdef CONFIG_BLUERETRO_HW2
    if (hw_config.power_pin_polarity) {
        if (!gpio_get_level(POWER_ON_PIN) && gpio_get_level(RESET_PIN)) {
            hw_config.external_adapter = 1;
        }
    }
    else {
        if (gpio_get_level(POWER_ON_PIN) && gpio_get_level(RESET_PIN)) {
            hw_config.external_adapter = 1;
        }
    }
#else
    hw_config.external_adapter = 1;
#endif
#ifdef CONFIG_BLUERETRO_PS2
    /* La PCB de PS2 siempre es interna: el estado se lee en GPIO39 */
    hw_config.external_adapter = 0;
#endif
    if (hw_config.external_adapter) {
        printf("# %s: External adapter\n", __FUNCTION__);
    }
    else {
        printf("# %s: Internal adapter\n", __FUNCTION__);
    }
}

static void port_led_pulse(uint32_t pin) {
    if (pin) {
        PIN_FUNC_SELECT(GPIO_PIN_MUX_REG[pin], PIN_FUNC_GPIO);
        gpio_set_direction(pin, GPIO_MODE_OUTPUT);
        esp_rom_gpio_connect_out_signal(pin, ledc_periph_signal[LEDC_HIGH_SPEED_MODE].sig_out0_idx + LEDC_CHANNEL_0, 0, 0);
    }
}

static void set_leds_as_btn_status(uint8_t state) {
    ledc_set_duty_and_update(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, hw_config.led_flash_on_duty_cycle, 0);

    /* Use all port LEDs */
    for (uint32_t i = 0; i < hw_config.port_cnt; i++) {
        uint8_t pin = led_list[i];

        PIN_FUNC_SELECT(GPIO_PIN_MUX_REG[pin], PIN_FUNC_GPIO);
        gpio_set_direction(pin, GPIO_MODE_OUTPUT);
        if (state) {
            esp_rom_gpio_connect_out_signal(pin, ledc_periph_signal[LEDC_LOW_SPEED_MODE].sig_out0_idx + LEDC_CHANNEL_1, 0, 0);
        }
    }

    /* Use error LED as well */
    if (state) {
        esp_rom_gpio_connect_out_signal(err_led_pin, ledc_periph_signal[LEDC_LOW_SPEED_MODE].sig_out0_idx + LEDC_CHANNEL_1, 0, 0);
    }
    else {
        esp_rom_gpio_connect_out_signal(err_led_pin, ledc_periph_signal[LEDC_HIGH_SPEED_MODE].sig_out0_idx + LEDC_CHANNEL_0, 0, 0);
    }
}

static void power_on_hdl(void) {
#ifdef CONFIG_BLUERETRO_HW2
    static int32_t curr = 0, prev = 0;
    struct bt_dev *not_used;

    prev = curr;
    curr = sys_mgr_get_power();
    if (curr) {
        /* System is power on */
        bt_hci_inquiry_override(0);

        if (bt_host_get_active_dev(&not_used) < 0) {
            /* No Bt device */
            uint32_t port_cnt_loc = 0;

            for (uint32_t i = 0; i < hw_config.port_cnt; i++) {
                if (sense_port_is_empty(i)) {
                    port_cnt_loc++;
                }
            }
            if (port_cnt_loc == hw_config.port_cnt) {
                /* No wired controller */
                if (!bt_hci_get_inquiry()) {
                    bt_hci_start_inquiry();
                }
            }
        }
    }
    else {
        /* System is off */
        if (curr != prev) {
            /* Kick BT controllers on off transition */
            bt_host_disconnect_all();
        }
        else if (bt_host_get_hid_init_dev(&not_used) > -1) {
            /* Power on BT connect */
            bt_hci_inquiry_override(0);
            sys_mgr_power_on();
            return;
        }
        /* Make sure no inquiry while power off */
        bt_hci_inquiry_override(1);
        if (bt_hci_get_inquiry()) {
            bt_hci_stop_inquiry();
        }
    }
#endif /* CONFIG_BLUERETRO_HW2 */
}

static void wired_port_hdl(void) {
    uint32_t update = 0;
    uint16_t port_mask = 0;
    uint8_t err_led_set = 0;

    for (int32_t i = 0, j = 0, idx = 0; i < BT_MAX_DEV; i++) {
        struct bt_dev *device = NULL;
        uint8_t bt_ready = 0;

        bt_host_get_dev_from_id(i, &device);

        for (; j < hw_config.port_cnt; j++) {
            if (sense_port_is_empty(j)) {
                j++;
                break;
            }
            set_port_led(j, 0);
            idx++;
        }

        bt_ready = atomic_test_bit(&device->flags, BT_DEV_HID_INIT_DONE);

#ifdef CONFIG_BLUERETRO_HW2
        int32_t prev_idx = device->ids.out_idx;
#endif
        device->ids.out_idx = idx;
        if ((hw_config.hotplug && bt_ready) || !hw_config.hotplug) {
            port_mask |= BIT(idx) | adapter_get_out_mask(idx);
        }
        idx++;


        if (device->ids.out_idx < hw_config.port_cnt) {
            if (bt_ready) {
                set_port_led(device->ids.out_idx, 1);
            }
            else if (get_port_led_pin(device->ids.out_idx) != current_pulse_led) {
                set_port_led(device->ids.out_idx, 0);
            }
        }

        if (!bt_ready && !err_led_set) {
            uint8_t new_led = (device->ids.out_idx < hw_config.port_cnt) ? get_port_led_pin(device->ids.out_idx) : 0;

            if (bt_hci_get_inquiry()) {
                port_led_pulse(new_led);
                err_led_set = 1;
                current_pulse_led = new_led;
            }
            else {
                current_pulse_led = 0;
            }
        }

#ifdef CONFIG_BLUERETRO_HW2
        if (device->ids.out_idx != prev_idx) {
            update++;
            printf("# %s: BTDEV %ld map to WIRED %ld\n", __FUNCTION__, i, device->ids.out_idx);
            if (bt_ready) {
                struct raw_fb fb_data = {0};

                fb_data.header.wired_id = device->ids.out_idx;
                fb_data.header.type = FB_TYPE_PLAYER_LED;
                fb_data.header.data_len = 0;
                adapter_q_fb(&fb_data);
            }
        }
#endif
    }
    if (hw_config.hotplug) {
        if (port_state != port_mask) {
            update++;
        }
    }
    if (update && !mc_get_state()) {
        printf("# %s: Update ports state: %04X\n", __FUNCTION__, port_mask);
        wired_bare_port_cfg(port_mask);
        port_state = port_mask;
        if (hw_config.ports_sense_p3_p4_as_output) {
            /* Toggle Wii classic sense line to force ctrl reinit */
            set_sense_out(SENSE_P3_PIN, 0);
            set_sense_out(SENSE_P4_PIN, 0);
            vTaskDelay(hw_config.ports_sense_output_ms / portTICK_PERIOD_MS);
            set_sense_out(SENSE_P3_PIN, 1);
            set_sense_out(SENSE_P4_PIN, 1);
        }
    }
}

static void boot_btn_hdl(void) {
    static uint32_t check_qdp = 0;
    static uint32_t inhibit_cnt = 0;
    uint32_t hold_cnt = 0;
    uint32_t state = 0;

    /* Let inhibit_cnt reach 0 before handling button again */
    if (inhibit_cnt && inhibit_cnt--) {
        /* Power off on quick double press */
        if (check_qdp && sys_mgr_get_power() && sys_mgr_get_boot_btn()) {
            sys_mgr_power_off();
            check_qdp = 0;
        }
        return;
    }
    check_qdp = 0;

    if (sys_mgr_get_boot_btn()) {
        set_leds_as_btn_status(1);

        while (sys_mgr_get_boot_btn()) {
            hold_cnt++;
            if (hold_cnt > (hw_config.sw_io0_hold_thres_ms[state] / 10) && state < SYS_MGR_BTN_STATE3) {
                ledc_set_duty_and_update(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, hw_config.led_flash_duty_cycle, 0);
                ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_1, hw_config.led_flash_hz[state]);
                state++;
            }
            if (hold_cnt == 3000) {
                printf("# FW will be factory reset\n");
                factory_reset = true;
            }
            vTaskDelay(10 / portTICK_PERIOD_MS);
        }

#ifndef CONFIG_BLUERETRO_SYSTEM_UNIVERSAL
        if (hw_config.external_adapter)
#endif
        {
            state++;
        }

        if (sys_mgr_get_power()) {
            /* System is on */
            switch (state) {
                case SYS_MGR_BTN_STATE0:
                    sys_mgr_reset();
                    check_qdp = 1;
                    break;
                case SYS_MGR_BTN_STATE1:
                    if (bt_hci_get_inquiry()) {
                        bt_hci_stop_inquiry();
                    }
                    else {
                        bt_host_disconnect_all();
                    }
                    break;
                case SYS_MGR_BTN_STATE2:
                    bt_hci_start_inquiry();
                    break;
                default:
                    sys_mgr_factory_reset();
                    break;
            }
        }
        else {
            /* System is off */
            switch (state) {
                case SYS_MGR_BTN_STATE0:
                    sys_mgr_power_on();
                    break;
                default:
                    set_reset(0);
                    sys_mgr_power_on();
                    set_reset(1);
                    break;
            }
        }

        set_leds_as_btn_status(0);
        inhibit_cnt = INHIBIT_CNT;
    }
}

#ifdef CONFIG_BLUERETRO_SGC
/* Boton touch (TTP223, salida momentanea) para Power, montado en el case.
   Toque corto con la consola apagada: prende.
   Mantenido 2.5s con la consola prendida: apaga.
   Mismo patron que check_home_btn_hold() del mando, pero para este boton
   fisico dedicado del gabinete. */
#define TOUCH_PWR_HOLD_US (2500 * 1000)   /* 2.5 segundos para apagar */

static void touch_pwr_btn_hdl(void) {
    static int64_t press_start = 0;
    static bool triggered = false;
    bool pressed = !gpio_get_level(TOUCH_PWR_PIN);

    if (pressed) {
        if (press_start == 0) {
            press_start = esp_timer_get_time();
            triggered = false;

            /* Toque corto con la consola apagada: prender */
            if (!sys_mgr_get_power()) {
                triggered = true;
                sys_mgr_power_on();
            }
        }
        else if (!triggered && sys_mgr_get_power() &&
                 (esp_timer_get_time() - press_start) >= TOUCH_PWR_HOLD_US) {
            /* Mantenido 2.5s con la consola prendida: apagar */
            triggered = true;
            sys_mgr_power_off();
        }
    }
    else {
        press_start = 0;
        triggered = false;
    }
}

/* LED de estado en la parte frontal del case.
   Consola prendida: brillo fijo.
   Consola en standby: efecto de "respiracion" (sube y baja suave, en
   loop, con una onda seno). Usa sys_mgr_get_power() -- el mismo chequeo
   de GPIO39 que ya existe -- asi que no hace falta leer nada nuevo.

   La onda de respiracion corre siempre en el fondo, prendida o no, y el
   brillo real nunca salta de golpe -- siempre se acerca de a poco hacia
   el objetivo (maximo fijo si esta prendida, el punto actual de la ola
   si esta en standby). Asi, al prender o apagar, el LED hace un cruce
   suave en vez de un salto brusco de un estado al otro. */
#define STATUS_LED_BREATHE_PERIOD_MS 4000   /* duracion de un ciclo completo (un poco mas lento) */
#define STATUS_LED_MAX_DUTY 8191            /* resolucion de 13 bits */
#define STATUS_LED_FADE_MS 400              /* duracion del cruce suave entre estados */
#define STATUS_LED_FADE_STEP (STATUS_LED_MAX_DUTY * 10 / STATUS_LED_FADE_MS)  /* avance max por tick de 10ms */

static void status_led_hdl(void) {
    static uint32_t phase_ms = 0;
    static int32_t current_duty = 0;
    int32_t target_duty;

    /* La onda de respiracion sigue corriendo siempre, prendida o no */
    float angle = (2.0f * (float)M_PI * (float)phase_ms) / (float)STATUS_LED_BREATHE_PERIOD_MS;
    float level = (sinf(angle) + 1.0f) / 2.0f;   /* 0.0 a 1.0 */
    uint32_t breathe_duty = (uint32_t)(level * STATUS_LED_MAX_DUTY);

    phase_ms += 10;   /* sys_mgr_task corre cada 10ms */
    if (phase_ms >= STATUS_LED_BREATHE_PERIOD_MS) {
        phase_ms = 0;
    }

    target_duty = sys_mgr_get_power() ? STATUS_LED_MAX_DUTY : (int32_t)breathe_duty;

    /* Acercar el brillo real al objetivo de a poco, nunca de golpe */
    if (current_duty < target_duty) {
        current_duty += STATUS_LED_FADE_STEP;
        if (current_duty > target_duty) {
            current_duty = target_duty;
        }
    }
    else if (current_duty > target_duty) {
        current_duty -= STATUS_LED_FADE_STEP;
        if (current_duty < target_duty) {
            current_duty = target_duty;
        }
    }

    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_4, current_duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_4);
}
#endif /* CONFIG_BLUERETRO_SGC */

static void sys_mgr_task(void *arg) {
    uint32_t cnt = 0;
    uint8_t *cmd;
    size_t cmd_len;

    while (1) {
        boot_btn_hdl();
#ifdef CONFIG_BLUERETRO_SGC
        touch_pwr_btn_hdl();
        status_led_hdl();
#endif

        /* Fetch system cmd to execute */
        if (cmd_q_hdl) {
            cmd = (uint8_t *)xRingbufferReceive(cmd_q_hdl, &cmd_len, 0);
            if (cmd) {
                if (sys_mgr_cmds[*cmd]) {
                    sys_mgr_cmds[*cmd]();
                }
                vRingbufferReturnItem(cmd_q_hdl, (void *)cmd);
            }
        }

        /* Update those only 1/32 loop */
        if ((cnt & 0x1F) == 0x1F) {
            wired_port_hdl();
            if (!hw_config.external_adapter) {
                power_on_hdl();
            }
        }
        cnt++;
        vTaskDelay(10 / portTICK_PERIOD_MS);
    }
}

#ifdef CONFIG_BLUERETRO_PS2
static void ps2_press(uint32_t ms) {
    gpio_set_level(POWER_ON_PIN, 0);
    vTaskDelay(ms / portTICK_PERIOD_MS);
    gpio_set_level(POWER_ON_PIN, 1);
}

/* Espera a que GPIO39 confirme el cambio, para no pulsar dos veces */
static void ps2_wait_power(int32_t state) {
    for (uint32_t t = 0; t < PS2_SENSE_TIMEOUT_MS && sys_mgr_get_power() != state; t += 10) {
        vTaskDelay(10 / portTICK_PERIOD_MS);
    }
}
#endif

static void sys_mgr_reset(void) {
#ifdef CONFIG_BLUERETRO_PS2
    if (sys_mgr_get_power()) {
        ps2_press(PS2_BTN_SHORT_MS);
    }
    return;
#endif
    set_reset(0);
    vTaskDelay(hw_config.reset_pin_pulse_ms / portTICK_PERIOD_MS);
    set_reset(1);
}

static void sys_mgr_inquiry_toggle(void) {
    if (bt_hci_get_inquiry()) {
        bt_hci_stop_inquiry();
    }
    else {
        bt_hci_start_inquiry();
    }
}

/* Genera un tono simple en el piezo, usando un timer/canal LEDC
   propio y separado de los que ya usan los LEDs de los puertos. */
static void beep(uint32_t freq_hz, uint32_t duration_ms) {
    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_2, freq_hz);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_3, 512);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_3);
    vTaskDelay(duration_ms / portTICK_PERIOD_MS);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_3, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_3);
}

static void beep_power_on(void) {
    beep(2200, 150);
}

static void beep_power_off(void) {
    /* Triple beep estilo PS3 */
    for (uint8_t i = 0; i < 3; i++) {
        beep(2600, 70);
        vTaskDelay(70 / portTICK_PERIOD_MS);
    }
}

static void sys_mgr_power_on(void) {
#ifdef CONFIG_BLUERETRO_PS2
    /* Si ya esta prendida, un toque corto la resetearia */
    if (!sys_mgr_get_power()) {
        beep_power_on();
        ps2_press(PS2_BTN_SHORT_MS);
        ps2_wait_power(1);
    }
    return;
#endif
    beep_power_on();
    set_power_on(1);
    if (!hw_config.power_pin_is_hold) {
        vTaskDelay(hw_config.power_pin_pulse_ms / portTICK_PERIOD_MS);
        set_power_on(0);
    }
}

static void sys_mgr_power_off(void) {
#ifdef CONFIG_BLUERETRO_PS2
    /* Si ya esta apagada, pulsar el boton la prenderia */
    if (sys_mgr_get_power()) {
        beep_power_off();
        bt_host_disconnect_all();
        ps2_press(PS2_BTN_HOLD_MS);
        ps2_wait_power(0);
    }
    return;
#endif
    beep_power_off();
    bt_host_disconnect_all();
#ifdef CONFIG_BLUERETRO_HW2
    if (hw_config.power_pin_is_hold) {
        set_power_on(0);
    }
    else {
        set_power_off(1);
        vTaskDelay(hw_config.power_pin_pulse_ms / portTICK_PERIOD_MS);
        set_power_off(0);
    }
#endif
}

static int32_t sys_mgr_get_power(void) {
#ifdef CONFIG_BLUERETRO_SYSTEM_UNIVERSAL
    return 1;
#else
    if (hw_config.external_adapter) {
        return 1;
    }
    else {
        return gpio_get_level(POWER_SENSE_PIN);
    }
#endif
}

static int32_t sys_mgr_get_boot_btn(void) {
    return !gpio_get_level(BOOT_BTN_PIN);
}

static void sys_mgr_factory_reset(void) {
    const esp_partition_t* partition = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, "otadata");
    if (factory_reset && partition) {
        esp_partition_erase_range(partition, 0, partition->size);
    }

    fs_reset();
    printf("BlueRetro factory reset\n");
    bt_host_disconnect_all();
    vTaskDelay(1000 / portTICK_PERIOD_MS);
    esp_restart();
}

static void sys_mgr_esp_restart(void) {
    vTaskDelay(1000 / portTICK_PERIOD_MS);
    esp_restart();
}

static void sys_mgr_deep_sleep(void) {
    vTaskDelay(1000 / portTICK_PERIOD_MS);
    esp_deep_sleep_start();
}

static void IRAM_ATTR sys_mgr_wired_reinit_task(void) {
    for (uint32_t i = 0; i < WIRED_MAX_DEV; i++) {
        adapter_init_buffer(i);
    }

    if (wired_adapter.system_id < WIRED_MAX) {
        wired_bare_init(chip_package);
    }
}

static void sys_mgr_wired_reset(void) {
    init_app_cpu_baremetal();
    start_app_cpu(sys_mgr_wired_reinit_task);
    port_state = 0;
}

void sys_mgr_cmd(uint8_t cmd) {
    if (cmd_q_hdl) {
        UBaseType_t ret = xRingbufferSend(cmd_q_hdl, &cmd, sizeof(cmd), portMAX_DELAY);
        if (ret != pdTRUE) {
            printf("# %s cmd_q full!\n", __FUNCTION__);
        }
    }
    else {
        printf("# %s cmd_q_hdl NULL!\n", __FUNCTION__);
        if (cmd == SYS_MGR_CMD_WIRED_RST) {
            /* For gameid cfg we may need to reset bare core very early */
            sys_mgr_wired_reset();
        }
    }
}

void sys_mgr_init(uint32_t package) {
    gpio_config_t io_conf = {0};

    io_conf.intr_type = GPIO_INTR_DISABLE;
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;

    io_conf.pin_bit_mask = 1ULL << BOOT_BTN_PIN;
    gpio_config(&io_conf);

#ifdef CONFIG_BLUERETRO_SGC
    /* Boton touch de Power (TTP223, salida momentanea, sin pull
       necesario porque el modulo maneja activamente los dos niveles). */
    io_conf.pin_bit_mask = 1ULL << TOUCH_PWR_PIN;
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io_conf);
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
#endif /* CONFIG_BLUERETRO_SGC */

    chip_package = package;
    err_led_pin = err_led_get_pin();

    ledc_timer_config_t ledc_timer = {
        .duty_resolution = LEDC_TIMER_20_BIT,
        .freq_hz = 2,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_1,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_channel_config_t ledc_channel = {
        .channel    = LEDC_CHANNEL_1,
        .duty       = hw_config.led_flash_on_duty_cycle,
        .gpio_num   = LED_P1_PIN,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .hpoint     = 0,
        .timer_sel  = LEDC_TIMER_1,
    };
    ledc_timer_config(&ledc_timer);
    ledc_channel_config(&ledc_channel);

    /* Timer y canal propios para el piezo (beeps de encendido/apagado),
       separados de los que usan los LEDs de los puertos. */
    ledc_timer_config_t piezo_timer = {
        .duty_resolution = LEDC_TIMER_10_BIT,
        .freq_hz = 2200,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_2,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_channel_config_t piezo_channel = {
        .channel    = LEDC_CHANNEL_3,
        .duty       = 0,
        .gpio_num   = PIEZO_PIN,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .hpoint     = 0,
        .timer_sel  = LEDC_TIMER_2,
    };
    ledc_timer_config(&piezo_timer);
    ledc_channel_config(&piezo_channel);

#ifdef CONFIG_BLUERETRO_SGC
    /* Timer y canal propios para el LED de estado (respiracion en
       standby / fijo prendida), separados de todo lo demas. */
    ledc_timer_config_t status_led_timer = {
        .duty_resolution = LEDC_TIMER_13_BIT,
        .freq_hz = 5000,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_3,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_channel_config_t status_led_channel = {
        .channel    = LEDC_CHANNEL_4,
        .duty       = 0,
        .gpio_num   = STATUS_LED_PIN,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .hpoint     = 0,
        .timer_sel  = LEDC_TIMER_3,
    };
    ledc_timer_config(&status_led_timer);
    ledc_channel_config(&status_led_channel);
#endif /* CONFIG_BLUERETRO_SGC */

    while (wired_adapter.system_id <= WIRED_AUTO) {
        boot_btn_hdl();
        vTaskDelay(10 / portTICK_PERIOD_MS);
    }

    cmd_q_hdl = xRingbufferCreate(32, RINGBUF_TYPE_NOSPLIT);
    if (cmd_q_hdl == NULL) {
        printf("# Failed to create cmd_q ring buffer\n");
    }

    switch (wired_adapter.system_id) {
        case GENESIS:
        case SATURN:
            hw_config.port_cnt = 2;
#ifdef CONFIG_BLUERETRO_HW2
            sense_list[0] = SENSE_P1_ALT_PIN;
            sense_list[1] = SENSE_P2_ALT_PIN;
            power_off_pin = POWER_OFF_ALT_PIN;
#endif
            break;
        case JAGUAR:
            hw_config.port_cnt = 1;
#ifdef CONFIG_BLUERETRO_HW2
            sense_list[0] = SENSE_P1_ALT_PIN;
            sense_list[1] = SENSE_P2_ALT_PIN;
#endif
            break;
        case WII_EXT:
            hw_config.port_cnt = 2;
            hw_config.power_pin_is_hold = 1;
            hw_config.ports_sense_input_polarity = 1;
            hw_config.power_pin_polarity = 1;
            hw_config.ports_sense_p3_p4_as_output = 1;
            break;
        case N64:
        case DC:
        case GC:
            hw_config.port_cnt = 4;
            break;
        case PARALLEL_1P:
        case PCE:
        case REAL_3DO:
        case JVS:
        case VBOY:
        case PARALLEL_1P_OD:
        case SEA_BOARD:
            hw_config.port_cnt = 1;
            break;
        default:
            hw_config.port_cnt = 2;
            break;
    }

#ifdef CONFIG_BLUERETRO_BT_H4_TRACE
    hw_config.port_cnt = 1;
#endif

    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
#ifdef CONFIG_BLUERETRO_HW2
    io_conf.pin_bit_mask = 1ULL << POWER_ON_PIN;
    gpio_config(&io_conf);
    io_conf.pin_bit_mask = 1ULL << RESET_PIN;
    gpio_config(&io_conf);
#endif

    internal_flag_init();

    hw_config_patch();

    err_led_cfg_update();

    led_init_cnt = hw_config.port_cnt;
    if (wired_adapter.system_id == PSX || wired_adapter.system_id == PS2) {
        led_init_cnt = 4;
    }

#ifdef CONFIG_BLUERETRO_HW2
    for (uint32_t i = 0; i < hw_config.port_cnt; i++) {
        io_conf.pin_bit_mask = 1ULL << sense_list[i];
        gpio_config(&io_conf);
    }
    io_conf.pin_bit_mask = 1ULL << POWER_SENSE_PIN;
    gpio_config(&io_conf);
#endif

#ifndef CONFIG_BLUERETRO_HW2
    for (uint32_t i = 0; i < sizeof(led_list); i++) {
        led_list[i] = hw_config.hw1_ports_led_pins[i];
    }
#endif

    io_conf.mode = GPIO_MODE_OUTPUT;
    for (uint32_t i = 0; i < led_init_cnt; i++) {
#ifdef CONFIG_BLUERETRO_HW2
        /* Skip pin 15 if alt sense pin are used */
        if (sense_list[0] == led_list[i]) {
            continue;
        }
#endif
        gpio_set_level(led_list[i], 0);
        io_conf.pin_bit_mask = 1ULL << led_list[i];
        gpio_config(&io_conf);

        if (i < hw_config.port_cnt) {
            /* Can't use GPIO mode on port LED as some wired driver overwrite whole GPIO port */
            /* Use unused LEDC channel 2 to force output low */
            esp_rom_gpio_connect_out_signal(led_list[i], ledc_periph_signal[LEDC_LOW_SPEED_MODE].sig_out0_idx + LEDC_CHANNEL_2, 0, 0);
        }
    }

#ifdef CONFIG_BLUERETRO_HW2
    if (hw_config.power_pin_od) {
        io_conf.mode = GPIO_MODE_OUTPUT_OD;
    }
    else {
        io_conf.mode = GPIO_MODE_OUTPUT;
    }
    set_power_on(0);
#ifdef CONFIG_BLUERETRO_PS2
    /* Open drain en reposo: solo tira a 0V, nunca inyecta voltaje */
    gpio_set_level(POWER_ON_PIN, 1);
    io_conf.mode = GPIO_MODE_OUTPUT_OD;
#endif
    io_conf.pin_bit_mask = 1ULL << POWER_ON_PIN;
    gpio_config(&io_conf);

    set_power_off(0);
    io_conf.pin_bit_mask = 1ULL << power_off_pin;
    gpio_config(&io_conf);

    gpio_set_level(RESET_PIN, 1);
    if (hw_config.reset_pin_od) {
        io_conf.mode = GPIO_MODE_OUTPUT_OD;
    }
    else {
        io_conf.mode = GPIO_MODE_OUTPUT;
    }
    io_conf.pin_bit_mask = 1ULL << RESET_PIN;
    gpio_config(&io_conf);

    if (hw_config.ports_sense_p3_p4_as_output) {
        /* Wii-ext got a sense line that we need to control */
        if (hw_config.ports_sense_output_od) {
            io_conf.mode = GPIO_MODE_OUTPUT_OD;
        }
        else {
            io_conf.mode = GPIO_MODE_OUTPUT;
        }
        io_conf.intr_type = GPIO_INTR_DISABLE;
        io_conf.pin_bit_mask = 1ULL << SENSE_P4_PIN;
        io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
        gpio_config(&io_conf);
        gpio_set_level(SENSE_P4_PIN, 1);
        io_conf.pin_bit_mask = 1ULL << SENSE_P3_PIN;
        gpio_config(&io_conf);
        gpio_set_level(SENSE_P3_PIN, 1);
    }

    /* If boot switch pressed at boot, trigger system on and goes to deep sleep */
    if (sys_mgr_get_boot_btn() && !sys_mgr_get_power()) {
        sys_mgr_power_on();
        sys_mgr_deep_sleep();
    }
#endif /* CONFIG_BLUERETRO_HW2 */

    xTaskCreatePinnedToCore(sys_mgr_task, "sys_mgr_task", 2048, NULL, 5, NULL, 0);
}
