/******************************Module*Header*******************************\
* Module Name: GpuInit.cxx
*
* Stage 2 gta8 Mali-G52 (UMS512 / T618) hardware bring-up probe.
*
* Register map (from mainline arch/arm64/boot/dts/sprd/ums512.dtsi and the
* sprd pmdomain/clock drivers):
*   0x327D0000  aon_apb_regs  (0x3000) - GPU_EB gate on AON APB (set @+0x1000)
*   0x327E0000  pmu_apb_regs  (0x3000) - GPU_TOP power domain cfg @0x30
*   0x60100000  gpu_apb_regs  (0x3000) - GPU clk/reset controller
*   0x60000000  Mali-G52 MMIO (0x100000)
*
* Clock/reset bit layout for 0x60100000 (drivers/clk/sprd/ums512-clk.c):
*   +0x04 GPU core: gate BIT(0), mux [6:4], div [10:8]
*   +0x08 GPU mem : gate BIT(0), mux [6:4], div [10:8]
*   +0x0C GPU sys : gate BIT(0), div [6:4]
*   +0x1000/+0x2000 reset assert/deassert (BIT(0) core, BIT(1) sys req)
*
* The probe is deliberately conservative: only the GPU_TOP domain gate,
* domain power-on, reset deassert and clock gates are touched, and the GPU
* core/mem parent mux is set to the always-on 26 MHz oscillator.
\**************************************************************************/

#include "BDD.hxx"
#include "GpuInit.hxx"

#pragma code_seg("PAGE")

#define GTA8_GPU_MMIO_PHYS        0x60000000ULL
#define GTA8_GPU_MMIO_SIZE        0x00100000UL
#define GTA8_GPU_APB_PHYS         0x60100000ULL
#define GTA8_GPU_APB_SIZE         0x00003000UL
#define GTA8_AON_APB_PHYS         0x327D0000ULL
#define GTA8_AON_APB_SIZE         0x00003000UL
#define GTA8_PMU_APB_PHYS         0x327E0000ULL
#define GTA8_PMU_APB_SIZE         0x00003000UL

// AON APB gates (drivers/clk/sprd/ums512-clk.c, gpu_eb):
// reg 0x0, set offset 0x1000, mask BIT(11).
#define GTA8_AON_GPU_EB_SET       0x1000UL
#define GTA8_AON_GPU_EB_MASK      (1UL << 11)

// PMU power domain GPU_TOP: pd_cfg_offs 0x30, force-shutdown bits [25:24].
// Power-on clears the force shutdown via the +0x2000 register.
#define GTA8_PMU_GPU_TOP_PWR_ON   0x2030UL
#define GTA8_PMU_FORCE_SHUTDOWN   0x03000000UL

// GPU APB clock/reset controller.
#define GTA8_GPU_CLK_CORE         0x0004UL
#define GTA8_GPU_CLK_MEM          0x0008UL
#define GTA8_GPU_CLK_SYS          0x000CUL
#define GTA8_GPU_RESET_DEASSERT   0x2000UL
#define GTA8_GPU_RESET_CORE       (1UL << 0)

#define GTA8_GPU_CLK_GATE         (1UL << 0)
#define GTA8_GPU_CLK_MUX_MASK     (7UL << 4)
#define GTA8_GPU_CLK_DIV_MASK     (7UL << 8)
#define GTA8_GPU_SYS_DIV_MASK     (7UL << 4)

// Mall GPU registers (drivers/gpu/drm/panfrost/panfrost_regs.h).
#define MALI_GPU_ID               0x0000UL
#define MALI_GPU_L2_FEATURES      0x0004UL
#define MALI_GPU_CORE_FEATURES    0x0008UL
#define MALI_GPU_TILER_FEATURES   0x000CUL
#define MALI_GPU_MEM_FEATURES     0x0010UL
#define MALI_GPU_MMU_FEATURES     0x0014UL
#define MALI_GPU_AS_PRESENT       0x0018UL
#define MALI_GPU_JS_PRESENT       0x001CUL
#define MALI_GPU_INT_RAWSTAT      0x0020UL
#define MALI_GPU_INT_CLEAR        0x0024UL
#define MALI_GPU_INT_MASK         0x0028UL
#define MALI_GPU_CMD              0x0030UL
#define MALI_GPU_STATUS           0x0034UL
#define MALI_GPU_IRQ_RESET_DONE   (1UL << 8)
#define MALI_GPU_CMD_SOFT_RESET   0x00000001UL
#define MALI_GPU_SHADER_PRESENT_LO 0x0100UL
#define MALI_GPU_SHADER_PRESENT_HI 0x0104UL
#define MALI_GPU_TILER_PRESENT_LO  0x0110UL
#define MALI_GPU_L2_PRESENT_LO     0x0120UL
#define MALI_GPU_L2_PRESENT_HI     0x0124UL
#define MALI_GPU_COHERENCY_FEAT    0x0300UL
#define MALI_GPU_STACK_PRESENT_LO  0x0E00UL

static
_Ret_notnull_
PVOID
Gta8MapGpuRegion(
    _In_ ULONGLONG PhysicalAddress,
    _In_ ULONG Length)
{
    PAGED_CODE();

    PHYSICAL_ADDRESS Pa;
    Pa.QuadPart = PhysicalAddress;
    return MmMapIoSpace(Pa, Length, MmNonCached);
}

static
VOID
Gta8WriteReg(
    _In_ PUCHAR Base,
    _In_ ULONG Offset,
    _In_ ULONG Value)
{
    WRITE_REGISTER_ULONG((PULONG)(Base + Offset), Value);
}

static
ULONG
Gta8ReadReg(
    _In_ PUCHAR Base,
    _In_ ULONG Offset)
{
    return READ_REGISTER_ULONG((PULONG)(Base + Offset));
}

VOID
Gta8ProbeMaliGpu(VOID)
{
    PAGED_CODE();

    PUCHAR AonBase = NULL;
    PUCHAR PmuBase = NULL;
    PUCHAR GpuApbBase = NULL;
    PUCHAR GpuBase = NULL;

    AonBase = (PUCHAR)Gta8MapGpuRegion(GTA8_AON_APB_PHYS, GTA8_AON_APB_SIZE);
    PmuBase = (PUCHAR)Gta8MapGpuRegion(GTA8_PMU_APB_PHYS, GTA8_PMU_APB_SIZE);
    GpuApbBase = (PUCHAR)Gta8MapGpuRegion(GTA8_GPU_APB_PHYS, GTA8_GPU_APB_SIZE);
    GpuBase = (PUCHAR)Gta8MapGpuRegion(GTA8_GPU_MMIO_PHYS, GTA8_GPU_MMIO_SIZE);

    if (AonBase == NULL || PmuBase == NULL || GpuApbBase == NULL || GpuBase == NULL)
    {
        Gta8GpuLog("Mali probe: MmMapIoSpace failed aon=%p pmu=%p gpu_apb=%p gpu=%p",
                   AonBase, PmuBase, GpuApbBase, GpuBase);
        goto Exit;
    }

    Gta8GpuLog("Mali probe: begin (gpu=0x%08X apb=0x%08X)",
               (ULONG)GTA8_GPU_MMIO_PHYS, (ULONG)GTA8_GPU_APB_PHYS);

    // 1. Enable GPU_EB on AON APB (set register).
    Gta8WriteReg(AonBase, GTA8_AON_GPU_EB_SET, GTA8_AON_GPU_EB_MASK);

    // 2. Power on the GPU_TOP power domain (write to +0x2000 cfg register).
    Gta8WriteReg(PmuBase, GTA8_PMU_GPU_TOP_PWR_ON, GTA8_PMU_FORCE_SHUTDOWN);
    KeStallExecutionProcessor(50000); // 50 ms, matches sprd_pmu_power_on()

    // 3. Release the GPU APB reset (deassert register, core reset bit).
    Gta8WriteReg(GpuApbBase, GTA8_GPU_RESET_DEASSERT, GTA8_GPU_RESET_CORE);

    // 4. Configure GPU clocks: source 26 MHz osc (mux 0, div /1) and ungate.
    // These registers live inside the GPU_TOP domain and must only be read
    // after the domain and GPU_EB are enabled.
    ULONG CoreCtl = Gta8ReadReg(GpuApbBase, GTA8_GPU_CLK_CORE);
    CoreCtl &= ~(GTA8_GPU_CLK_MUX_MASK | GTA8_GPU_CLK_DIV_MASK);
    CoreCtl |= GTA8_GPU_CLK_GATE;
    Gta8WriteReg(GpuApbBase, GTA8_GPU_CLK_CORE, CoreCtl);

    ULONG MemCtl = Gta8ReadReg(GpuApbBase, GTA8_GPU_CLK_MEM);
    MemCtl &= ~(GTA8_GPU_CLK_MUX_MASK | GTA8_GPU_CLK_DIV_MASK);
    MemCtl |= GTA8_GPU_CLK_GATE;
    Gta8WriteReg(GpuApbBase, GTA8_GPU_CLK_MEM, MemCtl);

    ULONG SysCtl = Gta8ReadReg(GpuApbBase, GTA8_GPU_CLK_SYS);
    SysCtl &= ~GTA8_GPU_SYS_DIV_MASK;
    SysCtl |= GTA8_GPU_CLK_GATE;
    Gta8WriteReg(GpuApbBase, GTA8_GPU_CLK_SYS, SysCtl);

    KeStallExecutionProcessor(1000);

    Gta8GpuLog("Mali probe: clk core=0x%08X mem=0x%08X sys=0x%08X rst_deassert=0x%08X",
               Gta8ReadReg(GpuApbBase, GTA8_GPU_CLK_CORE),
               Gta8ReadReg(GpuApbBase, GTA8_GPU_CLK_MEM),
               Gta8ReadReg(GpuApbBase, GTA8_GPU_CLK_SYS),
               Gta8ReadReg(GpuApbBase, 0x0000UL));

    // 5. Soft-reset the GPU (panfrost_gpu_soft_reset sequence).
    Gta8WriteReg(GpuBase, MALI_GPU_INT_MASK, 0);
    Gta8WriteReg(GpuBase, MALI_GPU_INT_CLEAR, MALI_GPU_IRQ_RESET_DONE);
    Gta8WriteReg(GpuBase, MALI_GPU_CMD, MALI_GPU_CMD_SOFT_RESET);

    BOOLEAN ResetDone = FALSE;
    ULONG RawStat = 0;
    for (ULONG i = 0; i < 100; ++i)
    {
        RawStat = Gta8ReadReg(GpuBase, MALI_GPU_INT_RAWSTAT);
        if (RawStat & MALI_GPU_IRQ_RESET_DONE)
        {
            ResetDone = TRUE;
            break;
        }
        KeStallExecutionProcessor(1000); // 1 ms
    }

    Gta8GpuLog("Mali probe: soft_reset done=%u rawstat=0x%08X status=0x%08X",
               ResetDone ? 1u : 0u, RawStat,
               Gta8ReadReg(GpuBase, MALI_GPU_STATUS));

    Gta8WriteReg(GpuBase, MALI_GPU_INT_CLEAR, 0xFFFFFFFFUL);
    Gta8WriteReg(GpuBase, MALI_GPU_INT_MASK, 0);

    // 6. Read identification and feature registers.
    ULONG GpuId = Gta8ReadReg(GpuBase, MALI_GPU_ID);
    Gta8GpuLog("Mali probe: GPU_ID=0x%08X (product=0x%04X rev=0x%04X major=%u minor=%u status=%u)",
               GpuId,
               (GpuId >> 16) & 0xFFFF,
               GpuId & 0xFFFF,
               ((GpuId & 0xFFFF) >> 12) & 0xF,
               ((GpuId & 0xFFFF) >> 4) & 0xFF,
               (GpuId & 0xFFFF) & 0xF);

    Gta8GpuLog("Mali probe: L2=0x%08X Core=0x%08X Tiler=0x%08X Mem=0x%08X MMU=0x%08X AS=0x%08X JS=0x%08X",
               Gta8ReadReg(GpuBase, MALI_GPU_L2_FEATURES),
               Gta8ReadReg(GpuBase, MALI_GPU_CORE_FEATURES),
               Gta8ReadReg(GpuBase, MALI_GPU_TILER_FEATURES),
               Gta8ReadReg(GpuBase, MALI_GPU_MEM_FEATURES),
               Gta8ReadReg(GpuBase, MALI_GPU_MMU_FEATURES),
               Gta8ReadReg(GpuBase, MALI_GPU_AS_PRESENT),
               Gta8ReadReg(GpuBase, MALI_GPU_JS_PRESENT));

    Gta8GpuLog("Mali probe: shader_present=0x%08X%08X tiler_present=0x%08X l2_present=0x%08X%08X stack=0x%08X coherency=0x%08X",
               Gta8ReadReg(GpuBase, MALI_GPU_SHADER_PRESENT_HI),
               Gta8ReadReg(GpuBase, MALI_GPU_SHADER_PRESENT_LO),
               Gta8ReadReg(GpuBase, MALI_GPU_TILER_PRESENT_LO),
               Gta8ReadReg(GpuBase, MALI_GPU_L2_PRESENT_HI),
               Gta8ReadReg(GpuBase, MALI_GPU_L2_PRESENT_LO),
               Gta8ReadReg(GpuBase, MALI_GPU_STACK_PRESENT_LO),
               Gta8ReadReg(GpuBase, MALI_GPU_COHERENCY_FEAT));

    Gta8GpuLog("Mali probe: done");

Exit:
    if (GpuBase != NULL) { MmUnmapIoSpace(GpuBase, GTA8_GPU_MMIO_SIZE); }
    if (GpuApbBase != NULL) { MmUnmapIoSpace(GpuApbBase, GTA8_GPU_APB_SIZE); }
    if (PmuBase != NULL) { MmUnmapIoSpace(PmuBase, GTA8_PMU_APB_SIZE); }
    if (AonBase != NULL) { MmUnmapIoSpace(AonBase, GTA8_AON_APB_SIZE); }
}
