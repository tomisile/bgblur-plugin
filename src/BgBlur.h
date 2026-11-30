// BgBlur.h - shared definitions for the BgBlur effect (entry point, parameters).
#pragma once

#define PF_DEEP_COLOR_AWARE 1 // lets After Effects hand us 16-bit worlds (Premiere uses the pixel format suite)

#include "AEConfig.h"
#ifdef AE_OS_WIN
    #include <Windows.h>
#endif

#include "entry.h"
#include "AE_Effect.h"
#include "AE_EffectCB.h"
#include "AE_EffectCBSuites.h"
#include "SPBasic.h"         // defines SPAPI, needed by the Premiere header below
#include "PrSDKAESupport.h"   // Premiere pixel formats + PF_PixelFormatSuite
#include "AE_Macros.h"
#include "AEFX_SuiteHandlerTemplate.h"
#include "Param_Utils.h"

// Version 1.2.0 (development). Must match AE_Effect_Version in BgBlurPiPL.r:
// PF_VERSION(1,2,0,PF_Stage_DEVELOP,1) == 589825
#define BGBLUR_MAJOR_VERSION 1
#define BGBLUR_MINOR_VERSION 2
#define BGBLUR_BUG_VERSION   0
#define BGBLUR_STAGE_VERSION PF_Stage_DEVELOP
#define BGBLUR_BUILD_VERSION 1

// Parameter order as Premiere passes them in params[]. Index 0 is always the input layer.
enum
{
    BGBLUR_INPUT = 0,
    BGBLUR_BLUR_AMOUNT,
    BGBLUR_EDGE_SOFTNESS,
    BGBLUR_MASK_GROW,
    BGBLUR_HIGHLIGHT,
    BGBLUR_MIX,
    BGBLUR_QUALITY,
    BGBLUR_VIEW,
    BGBLUR_PROTECT_BOTTOM, // added in 1.1 (new controls go last so existing clips keep their settings)
    BGBLUR_USE_GPU,        // added in 1.2
    BGBLUR_NUM_PARAMS
};

// Disk IDs are saved inside Premiere projects. NEVER renumber or reuse them;
// only add new ones at the end.
enum
{
    DISK_ID_BLUR_AMOUNT = 1,
    DISK_ID_EDGE_SOFTNESS,
    DISK_ID_MASK_GROW,
    DISK_ID_HIGHLIGHT,
    DISK_ID_MIX,
    DISK_ID_QUALITY,
    DISK_ID_VIEW,
    DISK_ID_PROTECT_BOTTOM,
    DISK_ID_USE_GPU,
};

// Popup values are 1-based.
enum { QUALITY_DRAFT = 1, QUALITY_FINAL, QUALITY_NUM = QUALITY_FINAL };
enum { VIEW_RESULT = 1, VIEW_MASK, VIEW_BACKGROUND, VIEW_NUM = VIEW_BACKGROUND };

extern "C"
{
    DllExport PF_Err EffectMain(
        PF_Cmd cmd, PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output, void* extra);
}
