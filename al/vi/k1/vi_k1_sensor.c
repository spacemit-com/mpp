/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *------------------------------------------------------------------------------
 */

#include <stdlib.h>
#include <stdio.h>
#include <sys/stat.h>

#include "include/vi_k1_defs.h"
#include "include/vi_k1_ctx.h"
#include "include/vi_k1_sensor.h"

#define K1_VI_SENSOR_BOARD_ID 1

static BOOL K1_VI_IsSensorCfgMatch(const K1_VI_DEV_CTX_S *pstDevCtx, const SENSOR_CONFIG_S *pstCfg) {
    if (pstDevCtx == NULL || pstCfg == NULL)
        return MPP_FALSE;

    if ((U32)pstCfg->width != pstDevCtx->stAttr.u32Width || (U32)pstCfg->height != pstDevCtx->stAttr.u32Height)
        return MPP_FALSE;

    if (pstDevCtx->stAttr.u32MipiLaneNum != 0 && (U32)pstCfg->lane_num != pstDevCtx->stAttr.u32MipiLaneNum)
        return MPP_FALSE;

    return MPP_TRUE;
}

static S32 K1_VI_SelectSensorCfg(K1_VI_DEV_CTX_S *pstDevCtx) {
    U32 i = 0;
    SENSOR_CONFIG_S *pstCfg = NULL;

    if (pstDevCtx == NULL)
        return K1_VI_ERR_INVALID_PARAM;

    for (i = 0; i < (U32)pstDevCtx->stSensorCapability.sensor_capability.snr_config_num; i++) {
        pstCfg = &pstDevCtx->stSensorCapability.sensor_capability.snr_config[i];
        if (K1_VI_IsSensorCfgMatch(pstDevCtx, pstCfg) != MPP_TRUE)
            continue;

        pstDevCtx->pstSensorCfg = pstCfg;
        info("Selected sensor config %u: %ux%u\n", i, pstCfg->width, pstCfg->height);
        info(
            "Selected sensor config minFps maxFps: %f %f bitDepth=%d lane_num=%d\n",
            pstCfg->minFps,
            pstCfg->maxFps,
            pstCfg->bitDepth,
            pstCfg->lane_num);

        return K1_VI_SUCCESS;
    }
    return K1_VI_ERR_INVALID_PARAM;
}

static S32 K1_VI_GetSelectedSensorCfgIndex(const K1_VI_DEV_CTX_S *pstDevCtx) {
    ptrdiff_t iIndex = 0;

    if (pstDevCtx == NULL || pstDevCtx->pstSensorCfg == NULL ||
        pstDevCtx->stSensorCapability.sensor_capability.snr_config == NULL)
        return K1_VI_ERR_INVALID_PARAM;

    iIndex = pstDevCtx->pstSensorCfg - pstDevCtx->stSensorCapability.sensor_capability.snr_config;
    if (iIndex < 0 || (U32)iIndex >= (U32)pstDevCtx->stSensorCapability.sensor_capability.snr_config_num)
        return K1_VI_ERR_INVALID_PARAM;

    return (S32)iIndex;
}

VOID K1_VI_DiscoverSensors(VOID) {
    VI_DEV ViDev = 0;

    /* CCIC enumerates physical CSI ports; VI enumerates logical pipelines. */
    for (S32 s32SensorId = 0; s32SensorId < CCU_MAX_DEV_NUM && K1_VI_IsValidDev(ViDev); ++s32SensorId) {
        CHAR szPath[32];
        struct stat stNode;
        int s32Width = 0;
        int s32Height = 0;

        snprintf(szPath, sizeof(szPath), "/dev/cam_sensor%d", s32SensorId);
        if (stat(szPath, &stNode) != 0 || !S_ISCHR(stNode.st_mode))
            continue;

        K1_VI_DEV_CTX_S *pstDevCtx = &g_stK1ViCtx.astDevCtx[ViDev];
        S32 s32Ret = SPM_SENSORS_MODULE_Detect_Auto(
            pstDevCtx->szSensorName, &s32Width, &s32Height, s32SensorId, K1_VI_SENSOR_BOARD_ID);
        if (s32Ret != 0 || pstDevCtx->szSensorName[0] == '\0') {
            memset(pstDevCtx->szSensorName, 0, sizeof(pstDevCtx->szSensorName));
            info("No sensor detected at physical CSI %d (ret=%d)\n", s32SensorId, s32Ret);
            continue;
        }

        pstDevCtx->s32SensorId = s32SensorId;
        pstDevCtx->s32DetectedWidth = s32Width;
        pstDevCtx->s32DetectedHeight = s32Height;
        info("Mapped logical VI dev %d to physical CSI/sensor %d (%s, %dx%d)\n",
            ViDev, s32SensorId, pstDevCtx->szSensorName, s32Width, s32Height);
        ++ViDev;
    }
}

S32 K1_VI_GetSensorId(VI_DEV ViDev) {
    if (K1_VI_IsValidDev(ViDev) != MPP_TRUE)
        return K1_VI_ERR_INVALID_PARAM;

    const K1_VI_DEV_CTX_S *pstDevCtx = &g_stK1ViCtx.astDevCtx[ViDev];
    return pstDevCtx->szSensorName[0] != '\0' ? pstDevCtx->s32SensorId : K1_VI_ERR_NOT_SUPPORT;
}

S32 K1_VI_TryAutoInitSensor(VI_DEV ViDev) {
    K1_VI_DEV_CTX_S *pstDevCtx = NULL;
    SENSOR_CUSTOM_S stSnrCustom;
    int s32Ret = 0;
    S32 s32CfgIndex = 0;
    S32 s32SensorId = K1_VI_GetSensorId(ViDev);

    if (s32SensorId < 0)
        return s32SensorId;

    pstDevCtx = &g_stK1ViCtx.astDevCtx[ViDev];
    if (pstDevCtx->bSensorInfoValid == MPP_TRUE)
        return K1_VI_SUCCESS;
    if (pstDevCtx->pSensorHandle != NULL)
        return K1_VI_SUCCESS;

    memset(&stSnrCustom, 0, sizeof(stSnrCustom));
    stSnrCustom.dev_id = s32SensorId;
    stSnrCustom.i2c_addr = -1;
    stSnrCustom.board_id = K1_VI_SENSOR_BOARD_ID;

    if (pstDevCtx->s32DetectedWidth > 0 && pstDevCtx->s32DetectedHeight > 0) {
        pstDevCtx->stAttr.u32Width = (U32)pstDevCtx->s32DetectedWidth;
        pstDevCtx->stAttr.u32Height = (U32)pstDevCtx->s32DetectedHeight;
    }

    s32Ret = SPM_SENSORS_MODULE_Init(
        &pstDevCtx->pSensorHandle, pstDevCtx->szSensorName, s32SensorId,
        &pstDevCtx->stSensorModuleInfo, stSnrCustom.i2c_addr);
    info(
        "%s: SPM_SENSORS_MODULE_Init %s devId %d, i2cAddr %d, ret = %d\n",
        __func__,
        pstDevCtx->szSensorName,
        s32SensorId,
        stSnrCustom.i2c_addr,
        s32Ret);
    if (s32Ret != 0)
        return s32Ret;

    if (pstDevCtx->stSensorModuleInfo.snr_config_num > 0) {
        pstDevCtx->stSensorCapability.sensor_capability.snr_config_num = pstDevCtx->stSensorModuleInfo.snr_config_num;
        pstDevCtx->stSensorCapability.sensor_capability.snr_config =
            (SENSOR_CONFIG_S *)calloc(1, pstDevCtx->stSensorModuleInfo.snr_config_num * sizeof(SENSOR_CONFIG_S));
        if (pstDevCtx->stSensorCapability.sensor_capability.snr_config == NULL) {
            K1_VI_DeInitSensor(ViDev);
            return K1_VI_ERR_BUSY;
        }
    }

    s32Ret = SPM_SENSORS_MODULE_EnumCapability(pstDevCtx->pSensorHandle, &pstDevCtx->stSensorCapability);
    info(
        "%s: SPM_SENSORS_MODULE_EnumCapability ret = %d, config_num = %d\n",
        __func__,
        s32Ret,
        pstDevCtx->stSensorCapability.sensor_capability.snr_config_num);
    if (s32Ret != 0) {
        K1_VI_DeInitSensor(ViDev);
        return s32Ret;
    }

    s32Ret = K1_VI_SelectSensorCfg(pstDevCtx);
    if (s32Ret != K1_VI_SUCCESS) {
        K1_VI_DeInitSensor(ViDev);
        return s32Ret;
    }

    s32CfgIndex = K1_VI_GetSelectedSensorCfgIndex(pstDevCtx);
    if (s32CfgIndex < 0) {
        K1_VI_DeInitSensor(ViDev);
        return s32CfgIndex;
    }

    s32Ret = SPM_SENSOR_Open(pstDevCtx->pSensorHandle, stSnrCustom);

    if (s32Ret != 0) {
        K1_VI_DeInitSensor(ViDev);
        return s32Ret;
    }
    pstDevCtx->bSensorOpened = MPP_TRUE;

    s32Ret = SPM_SENSOR_GetOps(pstDevCtx->pSensorHandle, &pstDevCtx->stSensorOps);

    if (s32Ret != 0) {
        K1_VI_DeInitSensor(ViDev);
        return s32Ret;
    }

    s32Ret = SPM_SENSOR_Config(pstDevCtx->pSensorHandle, s32CfgIndex);

    if (s32Ret != 0) {
        K1_VI_DeInitSensor(ViDev);
        return s32Ret;
    }

    pstDevCtx->bSensorInfoValid = MPP_TRUE;
    pstDevCtx->bSensorAutoManaged = MPP_TRUE;

    return K1_VI_SUCCESS;
}

S32 K1_VI_StartSensor(VI_DEV ViDev) {
    K1_VI_DEV_CTX_S *pstDevCtx = NULL;
    int s32Ret = 0;

    if (K1_VI_IsValidDev(ViDev) != MPP_TRUE)
        return K1_VI_ERR_INVALID_PARAM;

    pstDevCtx = &g_stK1ViCtx.astDevCtx[ViDev];
    if (pstDevCtx->bSensorAutoManaged != MPP_TRUE || pstDevCtx->pSensorHandle == NULL)
        return K1_VI_SUCCESS;
    if (pstDevCtx->bSensorStreaming == MPP_TRUE)
        return K1_VI_SUCCESS;

    s32Ret = SPM_SENSOR_StreamOn(pstDevCtx->pSensorHandle);
    if (s32Ret != 0)
        return s32Ret;

    pstDevCtx->bSensorStreaming = MPP_TRUE;
    return K1_VI_SUCCESS;
}

S32 K1_VI_StopSensor(VI_DEV ViDev) {
    K1_VI_DEV_CTX_S *pstDevCtx = NULL;
    int s32Ret = 0;

    if (K1_VI_IsValidDev(ViDev) != MPP_TRUE)
        return K1_VI_ERR_INVALID_PARAM;

    pstDevCtx = &g_stK1ViCtx.astDevCtx[ViDev];
    if (pstDevCtx->bSensorAutoManaged != MPP_TRUE || pstDevCtx->pSensorHandle == NULL)
        return K1_VI_SUCCESS;
    if (pstDevCtx->bSensorStreaming != MPP_TRUE)
        return K1_VI_SUCCESS;

    s32Ret = SPM_SENSOR_StreamOff(pstDevCtx->pSensorHandle);
    if (s32Ret != 0)
        return s32Ret;

    pstDevCtx->bSensorStreaming = MPP_FALSE;
    return K1_VI_SUCCESS;
}

S32 K1_VI_DeInitSensor(VI_DEV ViDev) {
    K1_VI_DEV_CTX_S *pstDevCtx = NULL;

    if (K1_VI_IsValidDev(ViDev) != MPP_TRUE)
        return K1_VI_ERR_INVALID_PARAM;

    pstDevCtx = &g_stK1ViCtx.astDevCtx[ViDev];

    if (pstDevCtx->bVcmOpened == MPP_TRUE && pstDevCtx->pSensorHandle != NULL) {
        (void)SPM_VCM_Close(pstDevCtx->pSensorHandle);
        pstDevCtx->bVcmOpened = MPP_FALSE;
    }

    if (pstDevCtx->bSensorStreaming == MPP_TRUE)
        (void)K1_VI_StopSensor(ViDev);

    if (pstDevCtx->bSensorOpened == MPP_TRUE && pstDevCtx->pSensorHandle != NULL) {
        (void)SPM_SENSOR_Close(pstDevCtx->pSensorHandle);
        pstDevCtx->bSensorOpened = MPP_FALSE;
    }

    if (pstDevCtx->pSensorHandle != NULL) {
        (void)SPM_SENSORS_MODULE_Deinit(pstDevCtx->pSensorHandle);
        pstDevCtx->pSensorHandle = NULL;
    }

    if (pstDevCtx->stSensorCapability.sensor_capability.snr_config != NULL) {
        free(pstDevCtx->stSensorCapability.sensor_capability.snr_config);
        pstDevCtx->stSensorCapability.sensor_capability.snr_config = NULL;
    }

    pstDevCtx->stSensorCapability.sensor_capability.snr_config_num = 0;
    pstDevCtx->pstSensorCfg = NULL;
    pstDevCtx->bSensorStreaming = MPP_FALSE;

    if (pstDevCtx->bSensorAutoManaged == MPP_TRUE) {
        pstDevCtx->bSensorInfoValid = MPP_FALSE;
        memset(&pstDevCtx->stSensorOps, 0, sizeof(pstDevCtx->stSensorOps));
        memset(&pstDevCtx->stAfOps, 0, sizeof(pstDevCtx->stAfOps));
        pstDevCtx->bSensorAutoManaged = MPP_FALSE;
    }

    return K1_VI_SUCCESS;
}
