#include <assert.h>
#include <math.h>
#include <stdint.h>

#include "encoder.h"

static int approx(float a, float b)
{
    return fabsf(a - b) < 1e-4f;
}

int main(void)
{
    TIM_TypeDef timer = {0};
    Encoder_HandleTypeDef handle;
    const Encoder_InitTypeDef init = {
        .TIMx = &timer,
        .CountsPerRevolution = 1000U,
        .IC1Polarity = ENCODER_IC_POLARITY_RISING,
        .IC2Polarity = ENCODER_IC_POLARITY_RISING,
        .MaxCount = 0xFFFFU
    };

    assert(encoder_init(&handle, &init) == DRIVER_STATUS_OK);
    assert(timer.ARR == 0xFFFFU);

    timer.CNT = 65530U;
    assert(approx(encoder_calculate_speed_rpm(&handle, 100U), 0.0f));

    timer.CNT = 5U;
    assert(approx(encoder_calculate_speed_rpm(&handle, 200U), -6.6f));
    assert(handle.TotalCount == -11);
    assert(encoder_get_direction(&handle) == -1);

    timer.CNT = 65530U;
    assert(approx(encoder_calculate_speed_rpm(&handle, 300U), 6.6f));
    assert(handle.TotalCount == 0);
    assert(encoder_get_direction(&handle) == 1);

    assert(approx(encoder_calculate_speed_rpm(&handle, 400U), 0.0f));
    assert(encoder_get_direction(&handle) == 0);

    /* A single count in 100 ms at 1000 CPR is 0.6 rpm: the fraction must
     * survive (integer division used to report 0 here). */
    timer.CNT = (uint16_t)(timer.CNT - 1U);
    assert(approx(encoder_calculate_speed_rpm(&handle, 500U), 0.6f));
    return 0;
}
