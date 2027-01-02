#ifndef _GTA8_GPU_INIT_HXX_
#define _GTA8_GPU_INIT_HXX_

//
// Stage 2 Mali-G52 bring-up probe for gta8 (UMS512/T618).
// Powers up the GPU_TOP power domain, enables the GPU clocks, releases
// the GPU APB reset and reads the Mali identification/feature registers.
// Register sequences follow mainline drivers/pmdomain/sprd, drivers/clk/sprd
// and drivers/gpu/drm/panfrost.
//
VOID Gta8ProbeMaliGpu(VOID);

#endif // _GTA8_GPU_INIT_HXX_
