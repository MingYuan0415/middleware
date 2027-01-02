#ifndef __HOST_BLUEDROID_GATT_INT_H__
#define __HOST_BLUEDROID_GATT_INT_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TRUE true
#define FALSE false
#define GATT_SUCCESS 0
#define GATTS_SEND_SERVICE_CHANGE_MANUAL 1
#define GATTS_SRV_CHG_CMD_UPDATE_CLIENT 2
#define GATTS_SRV_CHG_CMD_READ_NUM_CLENTS 4

typedef bool BOOLEAN;
typedef uint8_t tGATTS_SRV_CHG_CMD;
typedef union
{
    struct
    {
        uint8_t bda[6];
        BOOLEAN srv_changed;
    } srv_chg;
} tGATTS_SRV_CHG_REQ;
typedef union
{
    uint8_t num_clients;
} tGATTS_SRV_CHG_RSP;

typedef struct
{
    BOOLEAN (*p_srv_chg_callback)(tGATTS_SRV_CHG_CMD, tGATTS_SRV_CHG_REQ *, tGATTS_SRV_CHG_RSP *);
} tGATT_APPL_INFO;

typedef struct
{
    tGATT_APPL_INFO cb_info;
} tGATT_CB;

extern tGATT_CB gatt_cb;
uint8_t GATTS_SetServiceChangeMode(uint8_t mode);
BOOLEAN GATTS_NVRegister(const tGATT_APPL_INFO *info);

#ifdef __cplusplus
}
#endif

#endif /* __HOST_BLUEDROID_GATT_INT_H__ */
