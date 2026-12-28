#include "driver/ppa.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>

static atomic_int s_registered = 0;
static atomic_uint s_calls = 0;
static atomic_bool s_mirror = false;
static atomic_bool s_fail = false;

void fake_ppa_expect(bool mirror, bool fail)
{
    assert(!atomic_load(&s_registered));
    atomic_store(&s_mirror, mirror);
    atomic_store(&s_fail, fail);
    atomic_store(&s_calls, 0U);
}

unsigned fake_ppa_calls(void)
{
    return atomic_load(&s_calls);
}

void fake_ppa_assert_idle(void)
{
    assert(!atomic_load(&s_registered));
}

esp_err_t ppa_register_client(const ppa_client_config_t *config, ppa_client_handle_t *handle)
{
    assert(config != NULL && config->oper_type == PPA_OPERATION_SRM);
    assert(handle != NULL && *handle == NULL);
    assert(!atomic_exchange(&s_registered, 1));
    *handle = (ppa_client_handle_t)&s_registered;
    return ESP_OK;
}

esp_err_t ppa_unregister_client(ppa_client_handle_t handle)
{
    assert(handle == (ppa_client_handle_t)&s_registered);
    assert(atomic_exchange(&s_registered, 0));
    return ESP_OK;
}

esp_err_t ppa_do_scale_rotate_mirror(ppa_client_handle_t handle, const ppa_srm_oper_config_t *cfg)
{
    assert(handle == (ppa_client_handle_t)&s_registered && atomic_load(&s_registered));
    assert(cfg != NULL && cfg->in.buffer != NULL && cfg->out.buffer != NULL);
    assert(cfg->mode == PPA_TRANS_MODE_BLOCKING);
    assert(((uintptr_t)cfg->out.buffer % 128U) == 0U);
#if MT_CAMERA_SQUARE
    assert(cfg->out.buffer_size == 480U * 480U * sizeof(uint16_t));
    assert(cfg->out.pic_w == 480U && cfg->out.pic_h == 480U);
#else
    assert(cfg->out.buffer_size == 320U * 480U * sizeof(uint16_t));
    assert(cfg->out.pic_w == 320U && cfg->out.pic_h == 480U);
#endif
    assert(cfg->out.srm_cm == PPA_SRM_COLOR_MODE_RGB565);
    assert(cfg->mirror_x == atomic_load(&s_mirror));
#if MT_CAMERA_SQUARE
    assert(cfg->in.pic_w == 640U && cfg->in.pic_h == 480U);
    assert(cfg->in.block_offset_x == 80U && cfg->in.block_w == 480U && cfg->in.block_h == 480U);
    assert(cfg->in.srm_cm == PPA_SRM_COLOR_MODE_YUV422_UYVY);
    assert(cfg->in.yuv_range == PPA_COLOR_RANGE_LIMIT);
    assert(cfg->in.yuv_std == PPA_COLOR_CONV_STD_RGB_YUV_BT601);
    assert(cfg->rotation_angle == PPA_SRM_ROTATION_ANGLE_270);
    assert(cfg->mirror_y && cfg->scale_x == 1.0f && cfg->scale_y == 1.0f);
#else
    assert(cfg->in.pic_w == 1280U && cfg->in.pic_h == 960U);
    assert(cfg->in.block_offset_x == 320U && cfg->in.block_w == 640U && cfg->in.block_h == 960U);
    assert(cfg->in.srm_cm == PPA_SRM_COLOR_MODE_RGB565);
    assert(cfg->rotation_angle == 0 && !cfg->mirror_y);
    assert(cfg->scale_x == 0.5f && cfg->scale_y == 0.5f);
#endif
    atomic_fetch_add(&s_calls, 1U);
    if (atomic_load(&s_fail))
    {
        return ESP_FAIL;
    }
    uint16_t *pixels = cfg->out.buffer;
    for (size_t i = 0; i < cfg->out.buffer_size / sizeof(uint16_t); ++i)
    {
        pixels[i] = UINT16_C(0x1357);
    }
    return ESP_OK;
}
