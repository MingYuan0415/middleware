#ifndef FAKE_DRIVER_PPA_H
#define FAKE_DRIVER_PPA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef void *ppa_client_handle_t;
typedef enum
{
    PPA_OPERATION_SRM = 1
} ppa_operation_t;
typedef enum
{
    PPA_SRM_COLOR_MODE_RGB565 = 1,
    PPA_SRM_COLOR_MODE_YUV422_UYVY = 2,
} ppa_srm_color_mode_t;
typedef enum
{
    PPA_COLOR_RANGE_LIMIT = 1
} ppa_color_range_t;
typedef enum
{
    PPA_COLOR_CONV_STD_RGB_YUV_BT601 = 1
} ppa_color_conv_std_t;
typedef enum
{
    PPA_SRM_ROTATION_ANGLE_270 = 1
} ppa_srm_rotation_angle_t;
typedef enum
{
    PPA_TRANS_MODE_BLOCKING = 1
} ppa_trans_mode_t;

typedef struct
{
    ppa_operation_t oper_type;
} ppa_client_config_t;

typedef struct
{
    struct
    {
        const void *buffer;
        uint32_t pic_w, pic_h, block_offset_x, block_w, block_h;
        ppa_srm_color_mode_t srm_cm;
        ppa_color_range_t yuv_range;
        ppa_color_conv_std_t yuv_std;
    } in;
    struct
    {
        void *buffer;
        size_t buffer_size;
        uint32_t pic_w, pic_h;
        ppa_srm_color_mode_t srm_cm;
    } out;
    float scale_x, scale_y;
    ppa_srm_rotation_angle_t rotation_angle;
    bool mirror_x, mirror_y;
    ppa_trans_mode_t mode;
} ppa_srm_oper_config_t;

esp_err_t ppa_register_client(const ppa_client_config_t *config, ppa_client_handle_t *handle);
esp_err_t ppa_unregister_client(ppa_client_handle_t handle);
esp_err_t ppa_do_scale_rotate_mirror(ppa_client_handle_t handle, const ppa_srm_oper_config_t *config);

void fake_ppa_expect(bool mirror, bool fail);
unsigned fake_ppa_calls(void);
void fake_ppa_assert_idle(void);

#endif
