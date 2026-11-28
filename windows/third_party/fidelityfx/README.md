AMD FidelityFX API headers (MIT licence, the notice is inside each file), unmodified, from
https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK tag v2.3.0 (commit 60f4ea81909200d8542eca14dccb2628b763a9a3):
Kits/FidelityFX/api/include/{ffx_api.h, ffx_api_types.h, dx12/ffx_api_dx12.h} and
Kits/FidelityFX/upscalers/include/ffx_upscale.h. Used by windows/src/ours/nr_upscaler_swap.cpp, which loads AMD's
signed runtime (amd_fidelityfx_loader_dx12.dll + amd_fidelityfx_upscaler_dx12.dll) at run time.
Also Kits/FidelityFX/framegeneration/include/{ffx_framegeneration.h, ffx_framegeneration_api_types.h,
dx12/ffx_api_framegeneration_dx12.h}, used by windows/src/ours/nr_framegen.cpp with AMD's signed
amd_fidelityfx_framegeneration_dx12.dll.
