/**
 ******************************************************************************
 * @file           : motor.c
 * @author         : Haoyi Chen
 * @date           : 2025-08-23
 * @brief          : Motor control and PWM output implementation
 ******************************************************************************
 * @details
 * This file implements motor GPIO/encoder initialization, start, direction and
 * shutdown control, and PWM output selection (STM32 TIM3 or FPGA).
 * Persistence lives in motor_config_store.c, overcurrent protection in
 * motor_protection.c and the FPGA UART link in motor_fpga_link.c.
 ******************************************************************************
 */

#include "bsp.h"
#include "motor_fpga_link.h"
#include "pid_controller.h"
#include "systick.h"
#include "SEGGER_RTT.h"

#include <math.h>
#include <stdbool.h>

/* External motor encoder handle - defined in event.c */
extern Encoder_HandleTypeDef motor_encoder;

/* Closed-loop PID controller instances */
static PID_Controller_t speed_pid;
static PID_Trace_t motor_pid_trace;
static uint8_t pid_initialized = 0U;
static int8_t applied_direction = -1;
/** @brief Ramped speed setpoint the speed PID actually tracks, in RPM. */
static float speed_setpoint_rpm = 0.0f;

#define SPEED_PID_INTEGRAL_LIMIT    10000.0f
/**
 * @brief Maximum setpoint change per speed-loop update (100 ms), as a
 *        percentage of motor_max_rpm.
 *
 * @details The speed loop follows a ramped setpoint instead of stepping
 *          straight to the target: a large step would otherwise drive the duty
 *          to 100 % on the first update, while back-EMF is still zero, and the
 *          inrush current trips overcurrent protection. 5 % per 100 ms covers
 *          the full speed range in 2 s, whatever motor_max_rpm is set to.
 */
#define SPEED_PID_RAMP_PERCENT_PER_UPDATE 5.0f
/** Open-loop PWM soft start: the applied duty rises by at most this many
 *  percentage points per control update (100 ms), so 0 -> 100 % takes 1 s,
 *  well inside the 2 s startup current window. Decreases apply immediately. */
#define PWM_RAMP_PERCENT_PER_UPDATE 10.0f
/** Live reversal: below this speed the direction pins are swapped */
#define DIRECTION_REVERSE_STOP_RPM   3.0f
/** Live reversal: swap anyway after this long (e.g. encoder not connected) */
#define DIRECTION_REVERSE_TIMEOUT_MS 1500U
/** Non-zero while a live direction change waits for the motor to slow down */
static uint8_t direction_reversing = 0U;
/** Timestamp at which the current live direction change started */
static uint32_t direction_reverse_start_ms = 0U;
/** Duty currently applied in open-loop PWM mode (ramps toward pwm_duty_cycle) */
static float pwm_applied_duty = 0.0f;
/** Output source the PWM ramp state belongs to; a change restarts from 0 % */
static uint8_t pwm_applied_source = 0U;

/**
 * @brief Move the ramped speed setpoint one step toward @p target_rpm.
 * @param target_rpm Final speed target in RPM.
 * @return The setpoint to use for this update.
 */
static float speed_setpoint_step(float target_rpm)
{
    const float step_rpm = motor_config.motor_max_rpm *
                           (SPEED_PID_RAMP_PERCENT_PER_UPDATE / 100.0f);

    if (speed_setpoint_rpm < target_rpm) {
        speed_setpoint_rpm += step_rpm;
        if (speed_setpoint_rpm > target_rpm) {
            speed_setpoint_rpm = target_rpm;
        }
    } else if (speed_setpoint_rpm > target_rpm) {
        speed_setpoint_rpm -= step_rpm;
        if (speed_setpoint_rpm < target_rpm) {
            speed_setpoint_rpm = target_rpm;
        }
    }
    return speed_setpoint_rpm;
}

static void motor_pid_ensure_init(void)
{
    if (pid_initialized != 0U) {
        return;
    }

    pid_controller_init(&speed_pid,
                        motor_config.speed_pid_kp,
                        motor_config.speed_pid_ki,
                        motor_config.speed_pid_kd,
                        0.0f,
                        100.0f);
    pid_controller_set_integral_limits(&speed_pid,
                                       -SPEED_PID_INTEGRAL_LIMIT,
                                       SPEED_PID_INTEGRAL_LIMIT);
    pid_trace_reset(&motor_pid_trace);

    pid_initialized = 1U;
}

/* Motor current monitor state */
Motor_Current_Monitor_t motor_monitor = {
    .state = MOTOR_STATE_STOPPED,
    .startup_start_time = 0U,
    .overcurrent_count = 0U,
    .current_threshold = CURRENT_RUNNING_THRESHOLD
};

/**
 * @brief Initialize motor control system
 * 
 * @details This function performs complete motor system initialization:
 *          1. Configures motor control GPIO pins as outputs
 *          2. Sets initial motor states (disabled, both direction pins low)
 *          3. Configures encoder GPIO pins for TIM4 encoder mode
 *          4. Initializes encoder with quadrature decoding
 *          5. Starts encoder counting for position feedback
 * 
 * @note Motor control pins:
 *       - PB0 (MOTOR_P_PIN): Motor positive control
 *       - PB1 (MOTOR_M_PIN): Motor negative control  
 *       - PE7 (MOTOR_ENABLE_PIN): Motor enable control
 *       - PB2: Additional GPIO output
 * 
 * @note Encoder pins:
 *       - PD12 (ENCODER_CH1_PIN): Encoder A phase input (TIM4_CH1)
 *       - PD13 (ENCODER_CH2_PIN): Encoder B phase input (TIM4_CH2)
 *
 * @warning This function assumes RCC clocks are already enabled for:
 *          GPIOB, GPIOD, GPIOE, and TIM4 peripherals
 */
void motor_init(void)
{
    /* Configure motor control pins as GPIO outputs */
    gpio_init(GPIOB, 2, GPIO_MODE_OUTPUT, GPIO_OTYPE_PP, GPIO_SPEED_MED, GPIO_NOPULL);    // Additional GPIO output
    gpio_init(MOTOR_P_PORT, MOTOR_P_PIN, GPIO_MODE_OUTPUT, GPIO_OTYPE_PP, GPIO_SPEED_MED, GPIO_NOPULL);        // Motor P control
    gpio_init(MOTOR_M_PORT, MOTOR_M_PIN, GPIO_MODE_OUTPUT, GPIO_OTYPE_PP, GPIO_SPEED_MED, GPIO_NOPULL);        // Motor M control
    gpio_init(MOTOR_ENABLE_PORT, MOTOR_ENABLE_PIN, GPIO_MODE_OUTPUT, GPIO_OTYPE_PP, GPIO_SPEED_MED, GPIO_NOPULL); // Motor enable
    gpio_init(MOTOR_PWM_PORT, MOTOR_PWM_PIN, GPIO_MODE_INPUT, GPIO_OTYPE_PP, GPIO_SPEED_LOW, GPIO_PULLDOWN);       // PWM pin idle low until a source is applied

    /* Configure motor pin initial states - motor should start in STOPPED state */
    gpio_write(MOTOR_ENABLE_PORT, MOTOR_ENABLE_PIN, 0);    // Initially disable motor for safety
    gpio_write(MOTOR_P_PORT, MOTOR_P_PIN, 0);              // Both direction pins low for safety
    gpio_write(MOTOR_M_PORT, MOTOR_M_PIN, 0);              // Both direction pins low for safety

    //Configure encoder GPIO pins for TIMx in encoder mode
    encoder_gpio_init(ENCODER_TIM, ENCODER_CH1_PORT, ENCODER_CH1_PIN, ENCODER_CH2_PORT, ENCODER_CH2_PIN, ENCODER_AF);  
    
    //Initialize encoder with TIM4
    static Encoder_InitTypeDef encoder_config = {
        .TIMx = ENCODER_TIM,                              // Use TIMx for encoder interface
        .CountsPerRevolution = 4680,                      // 1:90 geared motor: 13 lines × 90 gear ratio × 4 quad decoding = 4680
        .IC1Polarity = ENCODER_IC_POLARITY_RISING,        // A phase rising edge polarity
        .IC2Polarity = ENCODER_IC_POLARITY_RISING,        // B phase rising edge polarity
        .MaxCount = 0xFFFF                                // 16-bit timer maximum count value
    };
    
    // Initialize and start encoder counting 
    if (encoder_init(&motor_encoder, &encoder_config) == DRIVER_STATUS_OK) {
        encoder_start(&motor_encoder);                    // Start counting encoder pulses
    }
}

/**
 * @brief Set motor direction
 * 
 * @param direction Motor direction (0=clockwise, 1=counter-clockwise)
 * 
 * @details Controls motor direction via GPIO pins P/M regardless of PWM source.
 *          This function works with both STM32 and FPGA PWM configurations.
 */
void motor_set_direction(uint8_t direction)
{
    if (direction) {
        gpio_write(MOTOR_P_PORT, MOTOR_P_PIN, 1);        /* Counter-clockwise direction */
        gpio_write(MOTOR_M_PORT, MOTOR_M_PIN, 0);
        applied_direction = 1;
    } else {
        gpio_write(MOTOR_P_PORT, MOTOR_P_PIN, 0);        /* Clockwise direction */
        gpio_write(MOTOR_M_PORT, MOTOR_M_PIN, 1);
        applied_direction = 0;
    }
    
    SEGGER_RTT_printf(0, "Motor direction set: %s\r\n", direction ? "Counter-clockwise" : "Clockwise");
}

/**
 * @brief Enable motor with startup current protection
 * 
 * @details Enables motor operation and sets up startup current monitoring.
 *          Should be called after PWM configuration and direction setting.
 */
void motor_start(void)
{
    motor_state_start(&motor_monitor, systick_get_ms(), CURRENT_STARTUP_THRESHOLD);
    
    /* Enable motor */
    gpio_write(MOTOR_ENABLE_PORT, MOTOR_ENABLE_PIN, 1);
    
    SEGGER_RTT_printf(0, "Motor enabled with startup protection\r\n");
}

/**
 * @brief Perform emergency motor shutdown and reset monitoring state
 * 
 * @details This function safely shuts down the motor and resets all control signals:
 *          1. Immediately disables motor enable pin
 *          2. Sets both direction pins to safe state (both low)
 *          3. Resets motor monitoring state to STOPPED
 *          4. Clears overcurrent counter
 */
void motor_emergency_shutdown(void)
{
    /* Immediate motor shutdown */
    gpio_write(MOTOR_ENABLE_PORT, MOTOR_ENABLE_PIN, 0);  /* Disable motor */
    gpio_write(MOTOR_P_PORT, MOTOR_P_PIN, 0);            /* Stop both directions */
    gpio_write(MOTOR_M_PORT, MOTOR_M_PIN, 0);
    applied_direction = -1;
    pwm_applied_duty = 0.0f;
    direction_reversing = 0U;

    if (pid_initialized != 0U) {
        pid_controller_reset(&speed_pid);
    }
    
    motor_state_stop(&motor_monitor, CURRENT_RUNNING_THRESHOLD);
}

/**
 * @brief Update motor state and current threshold based on operational conditions
 * 
 * @details This function manages motor state transitions:
 *          - STOPPED: Motor is disabled, no current monitoring needed
 *          - STARTING: Motor just enabled, allows high inrush current for limited time
 *          - RUNNING: Motor in normal operation, strict current protection
 */
void motor_current_state_update(void)
{
    motor_state_update(&motor_monitor,
                       systick_get_ms(),
                       STARTUP_TIMEOUT_MS,
                       CURRENT_RUNNING_THRESHOLD);
}

/**
 * @brief Apply motor configuration based on current settings
 * 
 * @details Configures PWM output source (STM32/FPGA) and applies parameters.
 *          Sends UART commands to FPGA if needed.
 */
void motor_apply_config(void)
{
    static const char *const source_names[] = {"Disabled", "STM32", "FPGA", "Auto"};
    const char *source_str = (motor_config.output_source <= MOTOR_OUTPUT_AUTO) ?
                             source_names[motor_config.output_source] : "Invalid";
    /* Never jump to the requested duty: start from what is already applied
     * (0 % after a stop, a fault or a source change) and let
     * motor_control_update() ramp the rest. A lower request applies at once. */
    if ((motor_config.motor_control_mode != MOTOR_CONTROL_MODE_PWM) ||
        (motor_config.output_source != pwm_applied_source) ||
        (motor_monitor.state == MOTOR_STATE_STOPPED)) {
        pwm_applied_duty = 0.0f;
    }
    if (pwm_applied_duty > motor_config.pwm_duty_cycle) {
        pwm_applied_duty = motor_config.pwm_duty_cycle;
    }
    pwm_applied_source = motor_config.output_source;
    float initial_duty = pwm_applied_duty;

    SEGGER_RTT_printf(0, "Applying motor config: Mode=%d, Freq=%.1fHz, Duty=%.1f%%, Source=%s (%d)\r\n",
                     motor_config.motor_control_mode,
                     motor_config.pwm_frequency, initial_duty, 
                     source_str, motor_config.output_source);
    
    /* Reset PID state and the setpoint ramp */
    motor_pid_reset();

    /* Use unified PWM configuration function */
    motor_pwm_config(motor_config.pwm_frequency, initial_duty, motor_config.output_source);
    
    /* Handle motor enable/direction for non-disabled modes */
    if (motor_config.output_source > 0) {
        /* Set motor direction (controlled by STM32 GPIO for both STM32 and FPGA
         * PWM). While the motor is turning, a pending change is left to the
         * reversal sequence in motor_control_update() instead of swapping the
         * pins under load. */
        if ((applied_direction < 0) || (motor_monitor.state == MOTOR_STATE_STOPPED)) {
            motor_set_direction(motor_config.motor_direction);
        }
        /* Enable motor */
        motor_start();
    } else {
        motor_emergency_shutdown();
    }
    
    /* Reset protection fault status when applying new config */
    motor_protection_state.protection_fault = 0;
    /* Note: Don't reset restart_attempts here - only reset when motor runs successfully or user manually resets */
    motor_protection_state.fault_display_pending = 0;
}

/**
 * @brief Configure PWM output based on current motor configuration
 * 
 * @param frequency PWM frequency in Hz
 * @param duty_cycle PWM duty cycle in percentage (0-100)
 * @param output_source Output source selection (0=disabled, 1=STM32, 2=FPGA, 3=auto)
 * 
 * @details Handles PWM configuration based on output source:
 *          - STM32: Configures TIM3_CH1 on PB4 for PWM output
 *          - FPGA: Sends PWM parameters via UART
 *          - Auto: Both of the above; the board jumper picks the one in use
 *          - Disabled: Stops PWM output
 */
/**
 * @brief Release PB4 (TIM3_CH1) when the STM32 is not the PWM source
 *
 * @details Stopping TIM3 alone leaves PB4 in push-pull AF mode, frozen at
 *          whatever level the compare output had, and after reset PB4 is
 *          NJTRST with an internal pull-up. Either way a driver input still
 *          jumpered to PB4 would read a constant high, i.e. 100 % duty. As a
 *          pulled-down input the pin stops driving and the driver sees 0 %.
 */
static void motor_pwm_pin_release(void)
{
    tim_disable(TIM3);
    gpio_init(MOTOR_PWM_PORT, MOTOR_PWM_PIN, GPIO_MODE_INPUT, GPIO_OTYPE_PP, GPIO_SPEED_LOW, GPIO_PULLDOWN);
}

/**
 * @brief Program TIM3_CH1 on PB4 for the given frequency and duty cycle
 *
 * @details Leaves the motor enable pin untouched; the caller disables the
 *          motor before and enables it after, to avoid glitches.
 */
static void motor_stm32_pwm_setup(float frequency, float duty_cycle)
{
    /* Enable TIM3 clock */
    rcc_enable_tim_clock(TIM3);
    
    /* Configure PB4 as alternate function for TIM3_CH1 */
    gpio_init(MOTOR_PWM_PORT, MOTOR_PWM_PIN, GPIO_MODE_AF, GPIO_OTYPE_PP, GPIO_SPEED_HIGH, GPIO_NOPULL);
    gpio_set_af(MOTOR_PWM_PORT, MOTOR_PWM_PIN, MOTOR_PWM_AF);
    
    /* Calculate prescaler and period for desired frequency */
    uint32_t timer_clock = 84000000; // 84 MHz APB1 timer clock
    uint32_t desired_freq = (uint32_t)frequency;
    
    /* Find optimal prescaler and period combination */
    uint32_t prescaler = 1;
    uint32_t period = timer_clock / (prescaler * desired_freq);
    
    /* Adjust prescaler if period is too large (max 65535) */
    while (period > 65535 && prescaler < 65536) {
        prescaler *= 2;
        period = timer_clock / (prescaler * desired_freq);
    }
    
    /* Always disable timer first for clean reconfiguration */
    tim_disable(TIM3);
    
    /* Configure timer with calculated values */
    TIM_InitTypeDef tim_init_config = {
        .Prescaler = prescaler - 1,
        .Period = period - 1,
        .ClockDivision = TIM_CLOCKDIVISION_DIV1,
        .CounterMode = TIM_COUNTERMODE_UP
    };
    
    tim_init(TIM3, &tim_init_config);
    
    /* Calculate PWM pulse value for the initial duty cycle */
    uint32_t pulse = (uint32_t)((duty_cycle / 100.0f) * period);
    
    /* Configure PWM channel 1 */
    TIM_PWM_ConfigTypeDef pwm_config = {
        .Channel = TIM_CHANNEL_1,
        .Pulse = pulse,
        .OCMode = TIM_OCMODE_PWM1,
        .OCPolarity = TIM_OCPOLARITY_HIGH
    };
    
    tim_pwm_config(TIM3, &pwm_config);
    
    /* Ensure PWM output is properly enabled */
    TIM3->CR1 |= TIM_CR1_ARPE;  // Enable auto-reload preload
    TIM3->EGR |= TIM_EGR_UG;    // Generate update event to load all values
    
    tim_enable(TIM3);
    
    /* Wait for PWM to stabilize */
    for (volatile int i = 0; i < 10000; i++);
    
    SEGGER_RTT_printf(0, "STM32 PWM configured: %.1fHz, %.1f%% on PB4 (TIM3_CH1)\r\n", frequency, duty_cycle);
    SEGGER_RTT_printf(0, "TIM3 registers: PSC=%lu, ARR=%lu, CCR1=%lu, CR1=0x%lx, CCER=0x%lx\r\n", 
                     TIM3->PSC, TIM3->ARR, TIM3->CCR1, TIM3->CR1, TIM3->CCER);
}

void motor_pwm_config(float frequency, float duty_cycle, uint8_t output_source)
{
    switch (output_source) {
        case MOTOR_OUTPUT_DISABLED:
            /* Motor disabled - stop PWM output */
            motor_pwm_pin_release();
            gpio_write(MOTOR_ENABLE_PORT, MOTOR_ENABLE_PIN, 0);
            (void)motor_send_fpga_packet(frequency, 0.0f, 0U);
            SEGGER_RTT_printf(0, "PWM output disabled\r\n");
            break;

        case MOTOR_OUTPUT_STM32:
            /* STM32 PWM only: disable the motor during reconfiguration and park
             * the FPGA output at 0 % */
            gpio_write(MOTOR_ENABLE_PORT, MOTOR_ENABLE_PIN, 0);
            (void)motor_send_fpga_packet(frequency, 0.0f, 0U);
            motor_stm32_pwm_setup(frequency, duty_cycle);
            gpio_write(MOTOR_ENABLE_PORT, MOTOR_ENABLE_PIN, 1);
            break;

        case MOTOR_OUTPUT_FPGA:
            /* FPGA PWM only: release PB4 so it cannot drive the driver input */
            motor_pwm_pin_release();
            gpio_write(MOTOR_ENABLE_PORT, MOTOR_ENABLE_PIN, 0);
            motor_send_fpga_command(frequency, duty_cycle);
            gpio_write(MOTOR_ENABLE_PORT, MOTOR_ENABLE_PIN, 1);
            SEGGER_RTT_printf(0, "FPGA PWM command sent: %.1fHz, %.1f%%\r\n", frequency, duty_cycle);
            break;

        case MOTOR_OUTPUT_AUTO:
            /* Both outputs carry the same PWM; the hardware jumper decides
             * which one reaches the driver. The two are separate nets, so
             * driving both never makes them fight. */
            gpio_write(MOTOR_ENABLE_PORT, MOTOR_ENABLE_PIN, 0);
            motor_stm32_pwm_setup(frequency, duty_cycle);
            motor_send_fpga_command(frequency, duty_cycle);
            gpio_write(MOTOR_ENABLE_PORT, MOTOR_ENABLE_PIN, 1);
            SEGGER_RTT_printf(0, "Auto PWM (STM32 + FPGA): %.1fHz, %.1f%%\r\n", frequency, duty_cycle);
            break;

        default:
            SEGGER_RTT_printf(0, "Invalid output source: %d\r\n", output_source);
            break;
    }
}

void motor_set_pwm_duty(float duty_cycle)
{
    if (duty_cycle < 0.0f) {
        duty_cycle = 0.0f;
    } else if (duty_cycle > 100.0f) {
        duty_cycle = 100.0f;
    }

    const uint8_t source = motor_config.output_source;
    if ((source == MOTOR_OUTPUT_STM32) || (source == MOTOR_OUTPUT_AUTO)) {
        uint32_t period = TIM3->ARR + 1U;
        uint32_t pulse = (uint32_t)((duty_cycle / 100.0f) * (float)period);
        TIM3->CCR1 = pulse;
    }
    if ((source == MOTOR_OUTPUT_FPGA) || (source == MOTOR_OUTPUT_AUTO)) {
        motor_send_fpga_command(motor_config.pwm_frequency, duty_cycle);
    }
}

void motor_pid_reset(void)
{
    motor_pid_ensure_init();
    pid_controller_set_gains(&speed_pid,
                             motor_config.speed_pid_kp,
                             motor_config.speed_pid_ki,
                             motor_config.speed_pid_kd);
    pid_controller_reset(&speed_pid);
    speed_setpoint_rpm = 0.0f;
    pid_trace_reset(&motor_pid_trace);
}

const PID_Trace_t *motor_pid_get_trace(void)
{
    return &motor_pid_trace;
}

/**
 * @brief Change direction while running without plugging the motor
 *
 * @details Swapping the H-bridge direction pins of a turning motor makes the
 *          supply and the back-EMF add up and trips the overcurrent
 *          protection. A pending direction change therefore first forces the
 *          output to 0 %, waits until the motor has nearly stopped (or a
 *          timeout), swaps the pins, re-opens the startup current window and
 *          lets the normal ramp (PWM duty or PID setpoint) start from zero.
 *
 * @param measured_rpm Latest absolute speed in RPM
 * @return true while the reversal holds the output at 0 %
 */
static bool motor_direction_reversal_step(float measured_rpm)
{
    const int8_t wanted = (int8_t)motor_config.motor_direction;
    if (applied_direction == wanted) {
        direction_reversing = 0U;
        return false;
    }

    const uint32_t now = systick_get_ms();
    if (direction_reversing == 0U) {
        direction_reversing = 1U;
        direction_reverse_start_ms = now;
        pwm_applied_duty = 0.0f;
        pid_controller_reset(&speed_pid);
        speed_setpoint_rpm = 0.0f;
        motor_set_pwm_duty(0.0f);
        SEGGER_RTT_printf(0, "Direction change: braking to 0%%\r\n");
    }

    if ((measured_rpm > DIRECTION_REVERSE_STOP_RPM) &&
        ((now - direction_reverse_start_ms) < DIRECTION_REVERSE_TIMEOUT_MS)) {
        return true;
    }

    motor_set_direction(motor_config.motor_direction);
    motor_state_start(&motor_monitor, now, CURRENT_STARTUP_THRESHOLD);
    direction_reversing = 0U;
    return true;
}

void motor_control_update(float current_rpm)
{
    /* Keep a late-started or reset FPGA in sync with the current output */
    motor_fpga_link_refresh();

    if ((motor_config.output_source == 0U) ||
        (motor_protection_state.protection_fault != 0U) ||
        (motor_monitor.state == MOTOR_STATE_STOPPED)) {
        return;
    }

    motor_pid_ensure_init();

    if (motor_direction_reversal_step(fabsf(current_rpm))) {
        if (motor_config.motor_control_mode == MOTOR_CONTROL_MODE_PID_SPEED) {
            pid_trace_push(&motor_pid_trace, 0.0f, fabsf(current_rpm), 0.0f);
        }
        return;
    }

    if (motor_config.motor_control_mode == MOTOR_CONTROL_MODE_PID_SPEED) {
        pid_controller_set_gains(&speed_pid,
                                 motor_config.speed_pid_kp,
                                 motor_config.speed_pid_ki,
                                 motor_config.speed_pid_kd);

        float target_rpm = motor_config.motor_max_rpm *
                           (motor_config.pid_target_speed_percent / 100.0f);
        float measured_rpm = fabsf(current_rpm);
        if (target_rpm <= 0.0f) {
            pid_controller_reset(&speed_pid);
            speed_setpoint_rpm = 0.0f;
            motor_set_pwm_duty(0.0f);
            pid_trace_push(&motor_pid_trace, 0.0f, measured_rpm, 0.0f);
            return;
        }

        const float setpoint_rpm = speed_setpoint_step(target_rpm);
        float duty = pid_controller_compute(&speed_pid, setpoint_rpm, measured_rpm);
        motor_set_pwm_duty(duty);
        pid_trace_push(&motor_pid_trace, setpoint_rpm, measured_rpm, duty);
    } else {
        /* Open-loop PWM: ramp the applied duty up to the requested value */
        const float target_duty = motor_config.pwm_duty_cycle;
        if (pwm_applied_duty < target_duty) {
            pwm_applied_duty += PWM_RAMP_PERCENT_PER_UPDATE;
            if (pwm_applied_duty > target_duty) {
                pwm_applied_duty = target_duty;
            }
            motor_set_pwm_duty(pwm_applied_duty);
        } else if (pwm_applied_duty > target_duty) {
            pwm_applied_duty = target_duty;
            motor_set_pwm_duty(pwm_applied_duty);
        }
    }
}
