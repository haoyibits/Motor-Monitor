/**
 ******************************************************************************
 * @file           : motor_fpga_link.h
 * @brief          : UART link that sends PWM commands to the FPGA
 ******************************************************************************
 * @details
 * Internal interface of the motor service. Application code uses
 * motor_send_fpga_command() from motor.h instead.
 ******************************************************************************
 */

#ifndef MOTOR_FPGA_LINK_H
#define MOTOR_FPGA_LINK_H

#include <stdint.h>

#include "driver_status.h"

/**
 * @brief Initialize UART for FPGA communication
 *
 * @details Configures USART2 for FPGA communication at 115200 baud, 8N1.
 *
 * @return DriverStatus DRIVER_STATUS_OK on success
 */
DriverStatus motor_uart_init(void);

/**
 * @brief Encode and send one SET_PWM frame to the FPGA
 *
 * @param frequency PWM frequency in Hz
 * @param duty_cycle PWM duty cycle in percentage (0-100)
 * @param enable 1 to enable the FPGA PWM output, 0 to disable it
 *
 * @return DriverStatus DRIVER_STATUS_OK if the frame was transmitted
 */
DriverStatus motor_send_fpga_packet(float frequency,
                                    float duty_cycle,
                                    uint8_t enable);

/**
 * @brief Resend the last frame if none was sent for one second
 *
 * @details Frames are otherwise only sent when a value changes, so an FPGA
 *          that is powered up or reset later would keep its outputs off until
 *          the next change. Resending the last frame (enabled or not) once a
 *          second lets it pick up the current state. The STM32 does not wait
 *          for the FPGA's answer, so a missing FPGA costs only the ~1.3 ms
 *          transmit time per second. Call periodically from the main loop.
 */
void motor_fpga_link_refresh(void);

#endif /* MOTOR_FPGA_LINK_H */
