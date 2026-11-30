// BgBlurPiPL.r - the "PiPL" resource. Premiere reads this (without running any code)
// to learn the effect's name, category and entry point.
// Keep Name / Category / Match Name in sync with PluginDataEntryFunction2 in BgBlur.cpp.

#include "AEConfig.h"
#include "AE_EffectVers.h"

#ifndef AE_OS_WIN
	#include <AE_General.r>
#endif

resource 'PiPL' (16000) {
	{
		Kind {
			AEEffect
		},
		Name {
			"BgBlur"
		},
		Category {
			"BgBlur"
		},
#ifdef AE_OS_WIN
	#if defined(AE_PROC_INTELx64)
		CodeWin64X86 {"EffectMain"},
	#elif defined(AE_PROC_ARM64)
		CodeWinARM64 {"EffectMain"},
	#endif
#endif
		AE_PiPL_Version {
			2,
			0
		},
		AE_Effect_Spec_Version {
			PF_PLUG_IN_VERSION,
			PF_PLUG_IN_SUBVERS
		},
		AE_Effect_Version {
			589825	/* 1.2.0 dev build 1 = PF_VERSION(1,2,0,PF_Stage_DEVELOP,1) */
		},
		AE_Effect_Info_Flags {
			0
		},
		AE_Effect_Global_OutFlags {
			0x02000002	/* PF_OutFlag_DEEP_COLOR_AWARE | PF_OutFlag_WIDE_TIME_INPUT - must match GlobalSetup */
		},
		AE_Effect_Global_OutFlags_2 {
			0x00000000
		},
		AE_Effect_Match_Name {
			"BGBL BgBlur"
		},
		AE_Reserved_Info {
			0
		},
		AE_Effect_Support_URL {
			""
		}
	}
};
