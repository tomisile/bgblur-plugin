// BgBlur.cpp - plugin entry point, parameters and render dispatch.
//
// Milestone 6: model memory carried across frames (steady edges), per-clip IDs in sequence data.

#include "BgBlur.h"
#include "Composite.h"
#include "ImageOps.h"
#include "Log.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <vector>

namespace
{

const char* PixelFormatName(PrPixelFormat f)
{
    switch (f)
    {
    case PrPixelFormat_BGRA_4444_8u: return "BGRA_4444_8u";
    case PrPixelFormat_BGRA_4444_32f: return "BGRA_4444_32f";
    default: return "other";
    }
}

// Log each distinct format/size combination once, so the log stays short.
void LogRenderFormat(const char* host, const char* format, int w, int h, double scale)
{
    static std::mutex m;
    static std::set<std::string>* seen = new std::set<std::string>(); // never freed: safe at Premiere shutdown
    char buf[256];
    snprintf(buf, sizeof(buf), "%s %s %dx%d downsample=%.3f", host, format, w, h, scale);
    std::lock_guard<std::mutex> lock(m);
    if (seen->insert(buf).second)
        BgLog("Render: %s", buf);
}

PF_Err About(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef*[], PF_LayerDef*)
{
    PF_SPRINTF(out_data->return_msg, "BgBlur v%d.%d\rBackground bokeh for talking-head clips.",
        BGBLUR_MAJOR_VERSION, BGBLUR_MINOR_VERSION);
    return PF_Err_NONE;
}

PF_Err GlobalSetup(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef*[], PF_LayerDef*)
{
    out_data->my_version = PF_VERSION(
        BGBLUR_MAJOR_VERSION, BGBLUR_MINOR_VERSION, BGBLUR_BUG_VERSION, BGBLUR_STAGE_VERSION, BGBLUR_BUILD_VERSION);

    // Must match AE_Effect_Global_OutFlags in BgBlurPiPL.r.
    // WIDE_TIME_INPUT: we read earlier frames of the input (to warm up the model's memory after a jump).
    out_data->out_flags = PF_OutFlag_DEEP_COLOR_AWARE | PF_OutFlag_WIDE_TIME_INPUT;
    out_data->out_flags2 = 0;

    if (in_data->appl_id == kAppID_Premiere)
    {
        // Tell Premiere which pixel layouts we can process, most preferred first.
        AEFX_SuiteScoper<PF_PixelFormatSuite1> pfs(in_data, kPFPixelFormatSuite, kPFPixelFormatSuiteVersion1, out_data);
        pfs->ClearSupportedPixelFormats(in_data->effect_ref);
        pfs->AddSupportedPixelFormat(in_data->effect_ref, PrPixelFormat_BGRA_4444_32f);
        pfs->AddSupportedPixelFormat(in_data->effect_ref, PrPixelFormat_BGRA_4444_8u);
    }

    BgLog("GlobalSetup: host=%s version %d.%d", in_data->appl_id == kAppID_Premiere ? "Premiere" : "other",
        BGBLUR_MAJOR_VERSION, BGBLUR_MINOR_VERSION);
    return PF_Err_NONE;
}

PF_Err ParamsSetup(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef*[], PF_LayerDef*)
{
    PF_ParamDef def;

    PF_ADD_FLOAT_SLIDERX("Blur Amount", 0, 100, 0, 100, 30, PF_Precision_TENTHS, PF_ValueDisplayFlag_PIXEL, 0,
        DISK_ID_BLUR_AMOUNT);

    PF_ADD_FLOAT_SLIDERX("Edge Softness", 0, 20, 0, 20, 4, PF_Precision_TENTHS, PF_ValueDisplayFlag_PIXEL, 0,
        DISK_ID_EDGE_SOFTNESS);

    PF_ADD_FLOAT_SLIDERX("Mask Grow/Shrink", -20, 20, -20, 20, 0, PF_Precision_TENTHS, PF_ValueDisplayFlag_PIXEL, 0,
        DISK_ID_MASK_GROW);

    PF_ADD_FLOAT_SLIDERX("Highlight Bokeh", 0, 100, 0, 100, 50, PF_Precision_INTEGER, PF_ValueDisplayFlag_PERCENT, 0,
        DISK_ID_HIGHLIGHT);

    PF_ADD_FLOAT_SLIDERX("Mix", 0, 100, 0, 100, 100, PF_Precision_INTEGER, PF_ValueDisplayFlag_PERCENT, 0,
        DISK_ID_MIX);

    AEFX_CLR_STRUCT(def);
    PF_ADD_POPUP("Quality", QUALITY_NUM, QUALITY_FINAL, "Draft|Final", DISK_ID_QUALITY);

    AEFX_CLR_STRUCT(def);
    PF_ADD_POPUP("View", VIEW_NUM, VIEW_RESULT, "Result|Mask|Background only", DISK_ID_VIEW);

    // Keeps the bottom of the frame sharp (desk, mic arm in front of the person), fading in above the line.
    PF_ADD_FLOAT_SLIDERX("Protect Bottom", 0, 50, 0, 50, 0, PF_Precision_INTEGER, PF_ValueDisplayFlag_PERCENT, 0,
        DISK_ID_PROTECT_BOTTOM);

    // Run the AI model on the Intel GPU (DirectML). Untick to force the CPU, e.g. if the graphics driver misbehaves.
    AEFX_CLR_STRUCT(def);
    PF_ADD_CHECKBOX("Use GPU", "Intel GPU (DirectML) for the AI model", TRUE, 0, DISK_ID_USE_GPU);

    out_data->num_params = BGBLUR_NUM_PARAMS;
    return PF_Err_NONE;
}

PF_Err Render(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    PF_EffectWorld* input = &params[BGBLUR_INPUT]->u.ld;

    // Work out how the pixels are stored.
    ChannelType type = ChannelType::U8;
    int alphaIndex = 0;
    const char* hostName = "AE";
    const char* formatName = "ARGB 8-bit";
    if (in_data->appl_id == kAppID_Premiere)
    {
        hostName = "Premiere";
        AEFX_SuiteScoper<PF_PixelFormatSuite1> pfs(in_data, kPFPixelFormatSuite, kPFPixelFormatSuiteVersion1, out_data);
        PrPixelFormat fmt = PrPixelFormat_BGRA_4444_8u;
        pfs->GetPixelFormat(output, &fmt);
        formatName = PixelFormatName(fmt);
        alphaIndex = 3;
        if (fmt == PrPixelFormat_BGRA_4444_8u)
            type = ChannelType::U8;
        else if (fmt == PrPixelFormat_BGRA_4444_32f)
            type = ChannelType::F32;
        else
        {
            BgLog("Render: unsupported Premiere pixel format 0x%08X", static_cast<unsigned>(fmt));
            return PF_Err_BAD_CALLBACK_PARAM;
        }
    }
    else if (PF_WORLD_IS_DEEP(output))
    {
        type = ChannelType::U16;
        formatName = "ARGB 16-bit";
    }

    ImageView src;
    src.data = input->data;
    src.width = input->width;
    src.height = input->height;
    src.rowBytes = input->rowbytes;
    src.type = type;
    src.alphaIndex = alphaIndex;

    ImageView dst = src;
    dst.data = output->data;
    dst.width = output->width;
    dst.height = output->height;
    dst.rowBytes = output->rowbytes;

    // Playback/preview resolution: at 1/2 resolution Premiere sends half-size frames with
    // downsample = 1/2, so the radius is scaled to keep the look the same.
    const double scaleX = static_cast<double>(in_data->downsample_x.num) / std::max(1u, in_data->downsample_x.den);
    const double scaleY = static_cast<double>(in_data->downsample_y.num) / std::max(1u, in_data->downsample_y.den);
    const double scale = std::min(scaleX, scaleY);
    LogRenderFormat(hostName, formatName, src.width, src.height, scale);

    RenderSettings s;
    s.scale = scale;
    s.blurAmount = params[BGBLUR_BLUR_AMOUNT]->u.fs_d.value;
    s.edgeSoftness = params[BGBLUR_EDGE_SOFTNESS]->u.fs_d.value;
    s.maskGrow = params[BGBLUR_MASK_GROW]->u.fs_d.value;
    s.mix = static_cast<float>(params[BGBLUR_MIX]->u.fs_d.value / 100.0);
    s.draft = params[BGBLUR_QUALITY]->u.pd.value == QUALITY_DRAFT;
    switch (params[BGBLUR_VIEW]->u.pd.value)
    {
    case VIEW_MASK: s.view = RenderSettings::Mask; break;
    case VIEW_BACKGROUND: s.view = RenderSettings::Background; break;
    default: s.view = RenderSettings::Result; break;
    }
    s.highlight = static_cast<float>(params[BGBLUR_HIGHLIGHT]->u.fs_d.value / 100.0);
    s.protectBottom = static_cast<float>(params[BGBLUR_PROTECT_BOTTOM]->u.fs_d.value / 100.0);
    s.useGpu = params[BGBLUR_USE_GPU]->u.bd.value != 0;

    // Temporal memory: frame number = time / frame duration. Frames are matched by number plus a quick picture
    // comparison (Matting.cpp), not by effect instance: Premiere creates many short-lived copies of the effect
    // (one per render thread / export), so an ID stored per instance does not survive from frame to frame.
    // Earlier frames are fetched from Premiere when the model needs to warm up (after a jump).
    if (in_data->time_step > 0)
    {
        s.temporal = true;
        s.clipId = 0;
        s.frameIndex = std::llround(static_cast<double>(in_data->current_time) / in_data->time_step);
        const bool premiere = in_data->appl_id == kAppID_Premiere;
        s.fetchEarlier = [in_data, out_data, type, alphaIndex, premiere](
                             int framesBack, int fw, int fh, std::vector<float>& rgb) -> bool {
            static std::atomic<int> logged{0};
            auto fail = [&](const char* why, long code) {
                if (logged++ < 20)
                    BgLog("fetchEarlier: frame -%d (time %ld, step %ld, scale %lu) failed: %s (%ld)", framesBack,
                        static_cast<long>(in_data->current_time), static_cast<long>(in_data->time_step),
                        static_cast<unsigned long>(in_data->time_scale), why, code);
                return false;
            };
            const A_long t = in_data->current_time - framesBack * in_data->time_step;
            if (t < 0)
                return false; // before the start: normal, not logged
            PF_ParamDef p;
            AEFX_CLR_STRUCT(p);
            const PF_Err err = PF_CHECKOUT_PARAM(in_data, BGBLUR_INPUT, t, in_data->time_step, in_data->time_scale, &p);
            if (err != PF_Err_NONE)
                return fail("checkout error", err);
            bool ok = false;
            const char* why = nullptr;
            long code = 0;
            try
            {
                PF_EffectWorld* w = &p.u.ld;
                ChannelType wtype = type;
                int walpha = alphaIndex;
                if (!w->data || w->width <= 0 || w->height <= 0)
                    why = "no pixels returned";
                else if (premiere)
                {
                    // Earlier frames can come back in a different layout from the current one: Premiere 2023
                    // returns After Effects-style ARGB for checked-out frames (seen in the log), BGRA otherwise.
                    AEFX_SuiteScoper<PF_PixelFormatSuite1> pfs(
                        in_data, kPFPixelFormatSuite, kPFPixelFormatSuiteVersion1, out_data);
                    PrPixelFormat fmt = PrPixelFormat_Invalid;
                    pfs->GetPixelFormat(w, &fmt);
                    if (fmt == PrPixelFormat_BGRA_4444_8u)
                        wtype = ChannelType::U8, walpha = 3;
                    else if (fmt == PrPixelFormat_BGRA_4444_32f)
                        wtype = ChannelType::F32, walpha = 3;
                    else if (fmt == PrPixelFormat_ARGB_4444_8u)
                        wtype = ChannelType::U8, walpha = 0;
                    else if (fmt == PrPixelFormat_ARGB_4444_32f)
                        wtype = ChannelType::F32, walpha = 0;
                    else
                    {
                        why = "unsupported pixel format";
                        code = static_cast<long>(fmt);
                    }
                }
                if (!why)
                {
                    ImageView v;
                    v.data = w->data;
                    v.width = w->width;
                    v.height = w->height;
                    v.rowBytes = w->rowbytes;
                    v.type = wtype;
                    v.alphaIndex = walpha;
                    ResizeToPlanarRGB(v, fw, fh, rgb);
                    ok = true;
                }
            }
            catch (...)
            {
                PF_CHECKIN_PARAM(in_data, &p);
                throw;
            }
            PF_CHECKIN_PARAM(in_data, &p);
            if (!ok)
                return fail(why ? why : "unknown", code);
            return ok;
        };
    }

    if (src.width != dst.width || src.height != dst.height)
    {
        // Not expected in Premiere; the matte is computed at the input size, so just pass the frame through.
        BgLog("Render: input %dx%d differs from output %dx%d - passing through", src.width, src.height, dst.width,
            dst.height);
        CopyImage(src, dst);
        return PF_Err_NONE;
    }

    try
    {
        RenderBgBlur(src, dst, s);
    }
    catch (const std::bad_alloc&)
    {
        BgLog("Render: out of memory (%dx%d)", src.width, src.height);
        return PF_Err_OUT_OF_MEMORY;
    }
    return PF_Err_NONE;
}

} // namespace

extern "C" DllExport PF_Err PluginDataEntryFunction2(PF_PluginDataPtr inPtr, PF_PluginDataCB2 inPluginDataCallBackPtr,
    SPBasicSuite* inSPBasicSuitePtr, const char* inHostName, const char* inHostVersion)
{
    PF_Err result = PF_Err_INVALID_CALLBACK; // the SDK macro below assigns to a variable named "result"
    result = PF_REGISTER_EFFECT_EXT2(inPtr, inPluginDataCallBackPtr,
        "BgBlur",        // Name
        "BGBL BgBlur",   // Match name (unique ID; never change it)
        "BgBlur",        // Category
        AE_RESERVED_INFO,
        "EffectMain",
        "");
    return result;
}

static PF_Err HandleCommand(
    PF_Cmd cmd, PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    PF_Err err = PF_Err_NONE;
    try
    {
        switch (cmd)
        {
        case PF_Cmd_ABOUT: err = About(in_data, out_data, params, output); break;
        case PF_Cmd_GLOBAL_SETUP: err = GlobalSetup(in_data, out_data, params, output); break;
        case PF_Cmd_PARAMS_SETUP: err = ParamsSetup(in_data, out_data, params, output); break;
        case PF_Cmd_RENDER: err = Render(in_data, out_data, params, output); break;
        default: break;
        }
    }
    catch (PF_Err& thrown)
    {
        err = thrown;
    }
    catch (...)
    {
        BgLog("EffectMain: unexpected exception in cmd %d", static_cast<int>(cmd));
        err = PF_Err_INTERNAL_STRUCT_DAMAGED;
    }
    return err;
}

static void LogCrash(PF_Cmd cmd, unsigned long code, void* address)
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&LogCrash), &self);
    BgLog("CRASH in cmd %d: exception 0x%08lX at %p (BgBlur.aex base %p, offset 0x%llX)", static_cast<int>(cmd), code,
        address, self, static_cast<unsigned long long>(static_cast<char*>(address) - reinterpret_cast<char*>(self)));
}

static int CrashFilter(EXCEPTION_POINTERS* ep, PF_Cmd cmd)
{
    LogCrash(cmd, ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress);
    return EXCEPTION_EXECUTE_HANDLER;
}

// Entry point. A low-level crash (e.g. access violation) is written to %TEMP%\bgblur.log with its
// code and location, and reported to Premiere as an error instead of taking the host down.
PF_Err EffectMain(
    PF_Cmd cmd, PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output, void* extra)
{
    __try
    {
        return HandleCommand(cmd, in_data, out_data, params, output);
    }
    __except (CrashFilter(GetExceptionInformation(), cmd))
    {
        return PF_Err_INTERNAL_STRUCT_DAMAGED;
    }
}
