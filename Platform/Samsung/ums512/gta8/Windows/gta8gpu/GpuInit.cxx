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
#include "Stage4Blob.h"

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

// Additional GPU registers used by the Stage 3 MMU/job probe.
#define MALI_GPU_INT_STAT          0x002CUL
#define MALI_GPU_FAULT_STATUS      0x003CUL
#define MALI_GPU_FAULT_ADDRESS_LO  0x0040UL
#define MALI_GPU_FAULT_ADDRESS_HI  0x0044UL
#define MALI_GPU_JM_CONFIG         0x0F00UL
#define MALI_GPU_SHADER_READY_LO   0x0140UL
#define MALI_GPU_TILER_READY_LO    0x0150UL
#define MALI_GPU_L2_READY_LO       0x0160UL
#define MALI_GPU_SHADER_PWRON_LO   0x0180UL
#define MALI_GPU_TILER_PWRON_LO    0x0190UL
#define MALI_GPU_L2_PWRON_LO       0x01A0UL
#define MALI_GPU_SHADER_PWROFF_LO  0x01C0UL
#define MALI_GPU_TILER_PWROFF_LO   0x01D0UL
#define MALI_GPU_L2_PWROFF_LO      0x01E0UL
#define MALI_GPU_SHADER_PWRTRANS_LO 0x0200UL
#define MALI_GPU_TILER_PWRTRANS_LO  0x0210UL
#define MALI_GPU_L2_PWRTRANS_LO     0x0220UL

// Job control registers (Panfrost JOB_INT / JS slots, AS 0).
#define MALI_JOB_INT_RAWSTAT       0x1000UL
#define MALI_JOB_INT_CLEAR         0x1004UL
#define MALI_JOB_INT_MASK          0x1008UL
#define MALI_JOB_INT_STAT          0x100CUL
#define MALI_JOB_INT_JS_STATE      0x1010UL
#define MALI_JS_SLOT_BASE          0x1800UL
#define MALI_JS_SLOT_STRIDE        0x0080UL
#define MALI_JS_HEAD_LO(n)         (MALI_JS_SLOT_BASE + ((n) * MALI_JS_SLOT_STRIDE) + 0x00UL)
#define MALI_JS_TAIL_LO(n)         (MALI_JS_SLOT_BASE + ((n) * MALI_JS_SLOT_STRIDE) + 0x08UL)
#define MALI_JS_STATUS(n)          (MALI_JS_SLOT_BASE + ((n) * MALI_JS_SLOT_STRIDE) + 0x24UL)
#define MALI_JS_HEAD_NEXT_LO(n)    (MALI_JS_SLOT_BASE + ((n) * MALI_JS_SLOT_STRIDE) + 0x40UL)
#define MALI_JS_HEAD_NEXT_HI(n)    (MALI_JS_SLOT_BASE + ((n) * MALI_JS_SLOT_STRIDE) + 0x44UL)
#define MALI_JS_AFFINITY_NEXT_LO(n) (MALI_JS_SLOT_BASE + ((n) * MALI_JS_SLOT_STRIDE) + 0x50UL)
#define MALI_JS_AFFINITY_NEXT_HI(n) (MALI_JS_SLOT_BASE + ((n) * MALI_JS_SLOT_STRIDE) + 0x54UL)
#define MALI_JS_CONFIG_NEXT(n)     (MALI_JS_SLOT_BASE + ((n) * MALI_JS_SLOT_STRIDE) + 0x58UL)
#define MALI_JS_COMMAND_NEXT(n)    (MALI_JS_SLOT_BASE + ((n) * MALI_JS_SLOT_STRIDE) + 0x60UL)
#define MALI_JS_COMMAND(n)         (MALI_JS_SLOT_BASE + ((n) * MALI_JS_SLOT_STRIDE) + 0x20UL)
#define MALI_JS_FLUSH_ID_NEXT(n)   (MALI_JS_SLOT_BASE + ((n) * MALI_JS_SLOT_STRIDE) + 0x70UL)

#define MALI_JS_CONFIG_START_FLUSH_CLEAN_INVALIDATE (3UL << 8)
#define MALI_JS_CONFIG_JOB_CHAIN_FLAG              (1UL << 11)
#define MALI_JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE   (3UL << 12)
#define MALI_JS_CONFIG_ENABLE_FLUSH_REDUCTION       (1UL << 14)
#define MALI_JS_CONFIG_THREAD_PRI(n)                ((ULONG)(n) << 16)
#define MALI_JS_COMMAND_NOP                         0x00UL
#define MALI_JS_COMMAND_START                       0x01UL
#define MALI_JS_COMMAND_HARD_STOP                   0x03UL

// MMU and address-space registers.
#define MALI_MMU_INT_RAWSTAT       0x2000UL
#define MALI_MMU_INT_CLEAR         0x2004UL
#define MALI_MMU_INT_MASK          0x2008UL
#define MALI_MMU_INT_STAT          0x200CUL
#define MALI_MMU_AS_BASE           0x2400UL
#define MALI_MMU_AS_STRIDE         0x0040UL
#define MALI_AS_REG(as, off)       (MALI_MMU_AS_BASE + ((as) * MALI_MMU_AS_STRIDE) + (off))
#define MALI_AS_TRANSTAB_LO(as)    MALI_AS_REG((as), 0x00UL)
#define MALI_AS_TRANSTAB_HI(as)    MALI_AS_REG((as), 0x04UL)
#define MALI_AS_MEMATTR_LO(as)     MALI_AS_REG((as), 0x08UL)
#define MALI_AS_MEMATTR_HI(as)     MALI_AS_REG((as), 0x0CUL)
#define MALI_AS_LOCKADDR_LO(as)    MALI_AS_REG((as), 0x10UL)
#define MALI_AS_LOCKADDR_HI(as)    MALI_AS_REG((as), 0x14UL)
#define MALI_AS_COMMAND(as)        MALI_AS_REG((as), 0x18UL)
#define MALI_AS_FAULTSTATUS(as)    MALI_AS_REG((as), 0x1CUL)
#define MALI_AS_FAULTADDRESS_LO(as) MALI_AS_REG((as), 0x20UL)
#define MALI_AS_FAULTADDRESS_HI(as) MALI_AS_REG((as), 0x24UL)
#define MALI_AS_STATUS(as)         MALI_AS_REG((as), 0x28UL)
#define MALI_AS_TRANSCFG_LO(as)    MALI_AS_REG((as), 0x30UL)
#define MALI_AS_TRANSCFG_HI(as)    MALI_AS_REG((as), 0x34UL)

#define MALI_AS_COMMAND_UPDATE     0x01UL
#define MALI_AS_COMMAND_LOCK       0x02UL
#define MALI_AS_COMMAND_FLUSH_MEM  0x05UL
#define MALI_AS_STATUS_ACTIVE      0x01UL
#define MALI_AS_TRANSCFG_UNMAPPED  0x01UL

// ARM MALI LPAE page table encoding (drivers/iommu/io-pgtable-arm.c).
#define MALI_PTE_TYPE_BLOCK        (1ULL << 0)
#define MALI_PTE_TYPE_TABLE        (3ULL << 0)
#define MALI_PTE_HAP_READ          (1ULL << 6)
#define MALI_PTE_HAP_WRITE         (1ULL << 7)
#define MALI_PTE_SH_OS             (2ULL << 8)
#define MALI_PTE_ADDR_MASK         0x0000FFFFFFFFF000ULL

#define MALI_TEST_MEM_PAGES        8UL
#define MALI_TEST_PAGE_SIZE        0x1000UL
#define MALI_TEST_JOB_OFFSET       0x80UL
#define MALI_TEST_JOB_VA           0x40000080ULL
#define MALI_TEST_TARGET_VA        0x40001000ULL
#define MALI_TEST_MAGIC            0xCAFEBABEUL

// Stage 4: fullscreen red triangle render test into a 64x64 linear RGBA8888
// render target (expected pixel value 0xFFFF0000).
#define MALI_STAGE4_PT_PAGES       4UL
#define MALI_STAGE4_BLOB_PAGES     (GTA8_STAGE4_BLOB_SIZE / MALI_TEST_PAGE_SIZE)
#define MALI_STAGE4_HEAP_PAGES     (GTA8_STAGE4_HEAP_SIZE / MALI_TEST_PAGE_SIZE)
#define MALI_STAGE4_HEAP_L3_INDEX  ((GTA8_STAGE4_HEAP_GPU_BASE - GTA8_STAGE4_GPU_BASE) / MALI_TEST_PAGE_SIZE)
#define MALI_STAGE4_TOTAL_PAGES    (MALI_STAGE4_PT_PAGES + MALI_STAGE4_BLOB_PAGES + MALI_STAGE4_HEAP_PAGES)
// R8G8B8A8_UNORM linear render target: bytes in memory are R,G,B,A, so an
// opaque red pixel reads back as 0xFF0000FF in a little-endian 32-bit word.
#define MALI_STAGE4_RED_PIXEL      0xFF0000FFUL
#define MALI_STAGE4_PIXELS         (GTA8_STAGE4_RT_WIDTH * GTA8_STAGE4_RT_HEIGHT)
#define MALI_JOB_INT_DONE_SLOTS    ((1UL << 0) | (1UL << 1))
#define MALI_JOB_INT_ERR_SLOTS     ((1UL << 16) | (1UL << 17))

static
VOID
Gta8WriteReg(
    _In_ PUCHAR Base,
    _In_ ULONG Offset,
    _In_ ULONG Value);

static
ULONG
Gta8ReadReg(
    _In_ PUCHAR Base,
    _In_ ULONG Offset);

static
BOOLEAN
Gta8MaliWaitAsIdle(
    _In_ PUCHAR GpuBase,
    _In_ ULONG As,
    _In_ ULONG TimeoutMs)
{
    for (ULONG i = 0; i < TimeoutMs; ++i)
    {
        if ((Gta8ReadReg(GpuBase, MALI_AS_STATUS(As)) & MALI_AS_STATUS_ACTIVE) == 0)
        {
            return TRUE;
        }
        KeStallExecutionProcessor(1000);
    }
    return FALSE;
}

static
BOOLEAN
Gta8MaliMmuCommand(
    _In_ PUCHAR GpuBase,
    _In_ ULONG As,
    _In_ ULONG Command,
    _In_ ULONG TimeoutMs)
{
    if (!Gta8MaliWaitAsIdle(GpuBase, As, TimeoutMs))
    {
        return FALSE;
    }
    Gta8WriteReg(GpuBase, MALI_AS_COMMAND(As), Command);
    return Gta8MaliWaitAsIdle(GpuBase, As, TimeoutMs);
}

static
BOOLEAN
Gta8MaliMmuFlushMem(
    _In_ PUCHAR GpuBase,
    _In_ ULONG As,
    _In_ ULONG TimeoutMs)
{
    // Match panfrost mmu_hw_do_operation_locked(0, ~0ULL):
    // lock_region() encodes width=63, start=0 and issues AS_COMMAND_LOCK
    // before the operation command itself.
    if (!Gta8MaliWaitAsIdle(GpuBase, As, TimeoutMs))
    {
        return FALSE;
    }
    Gta8WriteReg(GpuBase, MALI_AS_LOCKADDR_LO(As), 63UL);
    Gta8WriteReg(GpuBase, MALI_AS_LOCKADDR_HI(As), 0UL);
    if (!Gta8MaliMmuCommand(GpuBase, As, MALI_AS_COMMAND_LOCK, TimeoutMs))
    {
        return FALSE;
    }
    return Gta8MaliMmuCommand(GpuBase, As, MALI_AS_COMMAND_FLUSH_MEM, TimeoutMs);
}

static
BOOLEAN
Gta8MaliWaitBitsEqual(
    _In_ PUCHAR GpuBase,
    _In_ ULONG Offset,
    _In_ ULONG Mask,
    _In_ ULONG Expected,
    _In_ ULONG TimeoutMs,
    _Out_ PULONG FinalValue)
{
    ULONG Value = 0;
    for (ULONG i = 0; i < TimeoutMs; ++i)
    {
        Value = Gta8ReadReg(GpuBase, Offset) & Mask;
        if (Value == (Expected & Mask))
        {
            *FinalValue = Value;
            return TRUE;
        }
        KeStallExecutionProcessor(1000);
    }
    *FinalValue = Value;
    return FALSE;
}

static
BOOLEAN
Gta8MaliWaitBitsClear(
    _In_ PUCHAR GpuBase,
    _In_ ULONG Offset,
    _In_ ULONG Mask,
    _In_ ULONG TimeoutMs,
    _Out_ PULONG FinalValue)
{
    return Gta8MaliWaitBitsEqual(GpuBase, Offset, Mask, 0UL, TimeoutMs, FinalValue);
}

static
VOID
Gta8TestMaliMmuAndJob(
    _In_ PUCHAR GpuBase)
{
    PVOID Mem = NULL;
    ULONG64 PhysBase = 0;
    ULONG ShaderPresentLo = 0;
    ULONG ShaderPresentHi = 0;
    ULONG TilerPresentLo = 0;
    ULONG L2PresentLo = 0;
    ULONG CoreMask = 0;
    ULONG ShaderMask = 0;
    ULONG TilerMask = 0;
    ULONG L2Mask = 0;
    BOOLEAN PowerOn = FALSE;
    BOOLEAN MmuEnabled = FALSE;
    BOOLEAN Success = FALSE;
    ULONG Final = 0;

    Gta8GpuLog("Mali stage3: begin MMU+job test");

    ShaderPresentLo = Gta8ReadReg(GpuBase, MALI_GPU_SHADER_PRESENT_LO);
    ShaderPresentHi = Gta8ReadReg(GpuBase, MALI_GPU_SHADER_PRESENT_HI);
    TilerPresentLo = Gta8ReadReg(GpuBase, MALI_GPU_TILER_PRESENT_LO);
    L2PresentLo = Gta8ReadReg(GpuBase, MALI_GPU_L2_PRESENT_LO);

    if (L2PresentLo == 1UL)
    {
        CoreMask = 0xFFFFFFFFUL;
    }
    else
    {
        CoreMask = ~(L2PresentLo - 1UL) & (L2PresentLo - 2UL);
    }
    ShaderMask = ShaderPresentLo & CoreMask;
    TilerMask = TilerPresentLo;
    L2Mask = L2PresentLo & CoreMask;

    // Allocate physically contiguous, uncached memory for page tables,
    // a job chain page, and a target page.
    PHYSICAL_ADDRESS Low;
    PHYSICAL_ADDRESS High;
    PHYSICAL_ADDRESS Boundary;
    Low.QuadPart = 0;
    High.QuadPart = (LONGLONG)0x000000FFFFFFFFFFULL; // 40-bit GPU PA
    Boundary.QuadPart = 0;
    Mem = MmAllocateContiguousMemorySpecifyCache(
        MALI_TEST_MEM_PAGES * MALI_TEST_PAGE_SIZE, Low, High, Boundary, MmNonCached);
    if (Mem == NULL)
    {
        Gta8GpuLog("Mali stage3: MmAllocateContiguousMemorySpecifyCache failed");
        goto Cleanup;
    }
    RtlZeroMemory(Mem, MALI_TEST_MEM_PAGES * MALI_TEST_PAGE_SIZE);
    PhysBase = MmGetPhysicalAddress(Mem).QuadPart & ~0xFFFULL;
    Gta8GpuLog("Mali stage3: mem virt=%p phys=0x%08X%08X",
               Mem, (ULONG)(PhysBase >> 32), (ULONG)PhysBase);

    // Build the 4-level ARM MALI LPAE page tables.
    // VA 0x40000000 -> page 4 (job) and 0x40001000 -> page 5 (target).
    volatile ULONG64 *L0 = (volatile ULONG64 *)((PUCHAR)Mem + 0 * MALI_TEST_PAGE_SIZE);
    volatile ULONG64 *L1 = (volatile ULONG64 *)((PUCHAR)Mem + 1 * MALI_TEST_PAGE_SIZE);
    volatile ULONG64 *L2 = (volatile ULONG64 *)((PUCHAR)Mem + 2 * MALI_TEST_PAGE_SIZE);
    volatile ULONG64 *L3 = (volatile ULONG64 *)((PUCHAR)Mem + 3 * MALI_TEST_PAGE_SIZE);

    ULONG64 LeafFlags = MALI_PTE_TYPE_BLOCK | MALI_PTE_HAP_READ |
                        MALI_PTE_HAP_WRITE | MALI_PTE_SH_OS;
    ULONG64 PteL1 = ((PhysBase + 1 * MALI_TEST_PAGE_SIZE) & MALI_PTE_ADDR_MASK) | MALI_PTE_TYPE_TABLE;
    ULONG64 PteL2 = ((PhysBase + 2 * MALI_TEST_PAGE_SIZE) & MALI_PTE_ADDR_MASK) | MALI_PTE_TYPE_TABLE;
    ULONG64 PteL3 = ((PhysBase + 3 * MALI_TEST_PAGE_SIZE) & MALI_PTE_ADDR_MASK) | MALI_PTE_TYPE_TABLE;
    ULONG64 PteJob = ((PhysBase + 4 * MALI_TEST_PAGE_SIZE) & MALI_PTE_ADDR_MASK) | LeafFlags;
    ULONG64 PteTarget = ((PhysBase + 5 * MALI_TEST_PAGE_SIZE) & MALI_PTE_ADDR_MASK) | LeafFlags;

    WRITE_REGISTER_ULONG64((volatile ULONG64 *)&L0[0], PteL1);
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)&L1[1], PteL2);
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)&L2[0], PteL3);
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)&L3[0], PteJob);
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)&L3[1], PteTarget);
    Gta8GpuLog("Mali stage3: pt L0=0x%08X%08X L1=0x%08X%08X L2=0x%08X%08X L3=0x%08X%08X",
               (ULONG)(PteL1 >> 32), (ULONG)PteL1,
               (ULONG)(PteL2 >> 32), (ULONG)PteL2,
               (ULONG)(PteL3 >> 32), (ULONG)PteL3,
               (ULONG)(PteJob >> 32), (ULONG)PteJob);
    Gta8GpuLog("Mali stage3: PTE target=0x%08X%08X",
               (ULONG)(PteTarget >> 32), (ULONG)PteTarget);

    // Build a minimal WRITE_VALUE job (56 bytes) at page 4 + 0x80.
    volatile ULONG *Job = (volatile ULONG *)((PUCHAR)Mem + 4 * MALI_TEST_PAGE_SIZE + MALI_TEST_JOB_OFFSET);
    for (ULONG i = 0; i < 14; ++i)
    {
        WRITE_REGISTER_ULONG((volatile ULONG *)&Job[i], 0);
    }
    // word4: is_64b=1, type=WRITE_VALUE(2), index=1
    WRITE_REGISTER_ULONG((volatile ULONG *)&Job[4], 1UL | (2UL << 1) | (1UL << 16));
    // payload at word8: address=target GPU VA, type=IMMEDIATE_32(6)
    WRITE_REGISTER_ULONG((volatile ULONG *)&Job[8], (ULONG)(MALI_TEST_TARGET_VA & 0xFFFFFFFFULL));
    WRITE_REGISTER_ULONG((volatile ULONG *)&Job[9], (ULONG)(MALI_TEST_TARGET_VA >> 32));
    WRITE_REGISTER_ULONG((volatile ULONG *)&Job[10], 6UL);
    WRITE_REGISTER_ULONG((volatile ULONG *)&Job[12], MALI_TEST_MAGIC);
    KeMemoryBarrier();

    // Power on L2, shader cores and tiler.
    Gta8WriteReg(GpuBase, MALI_GPU_JM_CONFIG, 0xFUL << 16);
    Gta8WriteReg(GpuBase, MALI_GPU_L2_PWRON_LO, L2Mask);
    BOOLEAN L2Ready = Gta8MaliWaitBitsEqual(GpuBase, MALI_GPU_L2_READY_LO, L2Mask, L2Mask, 100, &Final);
    ULONG L2ReadyVal = Final;
    Gta8WriteReg(GpuBase, MALI_GPU_SHADER_PWRON_LO, ShaderMask);
    BOOLEAN ShaderReady = Gta8MaliWaitBitsEqual(GpuBase, MALI_GPU_SHADER_READY_LO, ShaderMask, ShaderMask, 100, &Final);
    ULONG ShaderReadyVal = Final;
    Gta8WriteReg(GpuBase, MALI_GPU_TILER_PWRON_LO, TilerMask);
    BOOLEAN TilerReady = Gta8MaliWaitBitsEqual(GpuBase, MALI_GPU_TILER_READY_LO, TilerMask, TilerMask, 100, &Final);
    ULONG TilerReadyVal = Final;
    Gta8GpuLog("Mali stage3: power l2=%u(0x%X) shader=%u(0x%X) tiler=%u(0x%X)",
               L2Ready ? 1u : 0u, L2ReadyVal,
               ShaderReady ? 1u : 0u, ShaderReadyVal,
               TilerReady ? 1u : 0u, TilerReadyVal);
    if (!(L2Ready && ShaderReady && TilerReady))
    {
        goto Cleanup;
    }
    PowerOn = TRUE;

    // Program AS0 with ARM MALI LPAE tables.
    Gta8WriteReg(GpuBase, MALI_MMU_INT_MASK, 0);
    Gta8WriteReg(GpuBase, MALI_MMU_INT_CLEAR, 0xFFFFFFFFUL);
    Gta8WriteReg(GpuBase, MALI_MMU_INT_CLEAR, 0xFFFFFFFFUL);
    if (!Gta8MaliMmuFlushMem(GpuBase, 0, 100))
    {
        Gta8GpuLog("Mali stage3: MMU pre-enable FLUSH_MEM failed AS_STATUS=0x%08X",
                   Gta8ReadReg(GpuBase, MALI_AS_STATUS(0)));
        goto Cleanup;
    }

    ULONG64 Transtab = PhysBase | 3ULL | (1ULL << 2); // TABLE | READ_INNER
    ULONG64 Memattr = 0x00888D88ULL;
    Gta8WriteReg(GpuBase, MALI_AS_TRANSTAB_LO(0), (ULONG)Transtab);
    Gta8WriteReg(GpuBase, MALI_AS_TRANSTAB_HI(0), (ULONG)(Transtab >> 32));
    Gta8WriteReg(GpuBase, MALI_AS_MEMATTR_LO(0), (ULONG)Memattr);
    Gta8WriteReg(GpuBase, MALI_AS_MEMATTR_HI(0), (ULONG)(Memattr >> 32));
    Gta8WriteReg(GpuBase, MALI_AS_TRANSCFG_LO(0), 0UL); // ADRMODE_LEGACY
    Gta8WriteReg(GpuBase, MALI_AS_TRANSCFG_HI(0), 0UL);
    if (!Gta8MaliMmuCommand(GpuBase, 0, MALI_AS_COMMAND_UPDATE, 100))
    {
        Gta8GpuLog("Mali stage3: MMU UPDATE(enable) failed AS_STATUS=0x%08X",
                   Gta8ReadReg(GpuBase, MALI_AS_STATUS(0)));
        goto Cleanup;
    }
    MmuEnabled = TRUE;
    Gta8GpuLog("Mali stage3: MMU AS0 enabled transtab=0x%08X%08X memattr=0x%08X%08X status=0x%08X",
               (ULONG)(Transtab >> 32), (ULONG)Transtab,
               (ULONG)(Memattr >> 32), (ULONG)Memattr,
               Gta8ReadReg(GpuBase, MALI_AS_STATUS(0)));

    // Submit the WRITE_VALUE job on JS0.
    Gta8WriteReg(GpuBase, MALI_JOB_INT_MASK, 0);
    Gta8WriteReg(GpuBase, MALI_JOB_INT_CLEAR, 0x00070007UL);
    ULONG JsCmdNext = Gta8ReadReg(GpuBase, MALI_JS_COMMAND_NEXT(0));
    if (JsCmdNext != 0)
    {
        Gta8GpuLog("Mali stage3: JS0 not idle JS_COMMAND_NEXT=0x%08X", JsCmdNext);
        goto Cleanup;
    }
    Gta8WriteReg(GpuBase, MALI_JS_HEAD_NEXT_LO(0), (ULONG)(MALI_TEST_JOB_VA & 0xFFFFFFFFULL));
    Gta8WriteReg(GpuBase, MALI_JS_HEAD_NEXT_HI(0), (ULONG)(MALI_TEST_JOB_VA >> 32));
    Gta8WriteReg(GpuBase, MALI_JS_AFFINITY_NEXT_LO(0), ShaderPresentLo);
    Gta8WriteReg(GpuBase, MALI_JS_AFFINITY_NEXT_HI(0), ShaderPresentHi);
    // AS number is encoded in the low bits of JS_CONFIG; we use AS0.
    ULONG Cfg = 0UL |
                MALI_JS_CONFIG_THREAD_PRI(8) |
                MALI_JS_CONFIG_START_FLUSH_CLEAN_INVALIDATE |
                MALI_JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE |
                MALI_JS_CONFIG_JOB_CHAIN_FLAG |
                MALI_JS_CONFIG_ENABLE_FLUSH_REDUCTION;
    ULONG FlushId = Gta8ReadReg(GpuBase, 0x0038UL);
    Gta8WriteReg(GpuBase, MALI_JS_CONFIG_NEXT(0), Cfg);
    Gta8WriteReg(GpuBase, MALI_JS_FLUSH_ID_NEXT(0), FlushId);
    Gta8WriteReg(GpuBase, MALI_JS_COMMAND_NEXT(0), MALI_JS_COMMAND_START);
    Gta8GpuLog("Mali stage3: job submitted va=0x%08X%08X cfg=0x%08X flush_id=%u",
               (ULONG)(MALI_TEST_JOB_VA >> 32), (ULONG)MALI_TEST_JOB_VA,
               Cfg, FlushId);

    ULONG RawStat = 0;
    for (ULONG i = 0; i < 1000; ++i)
    {
        RawStat = Gta8ReadReg(GpuBase, MALI_JOB_INT_RAWSTAT);
        if (RawStat & ((1UL << 0) | (1UL << 16)))
        {
            break;
        }
        KeStallExecutionProcessor(1000);
    }
    BOOLEAN JobDone = (RawStat & (1UL << 0)) != 0;
    BOOLEAN JobErr = (RawStat & (1UL << 16)) != 0;

    ULONG TargetValue = READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Mem + 5 * MALI_TEST_PAGE_SIZE));
    ULONG TargetValue2 = READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Mem + 5 * MALI_TEST_PAGE_SIZE + 4));
    Success = JobDone && !JobErr && (TargetValue == MALI_TEST_MAGIC);

    Gta8GpuLog("Mali stage3: result done=%u err=%u success=%u target=0x%08X (0x%08X)",
               JobDone ? 1u : 0u, JobErr ? 1u : 0u, Success ? 1u : 0u,
               TargetValue, TargetValue2);
    Gta8GpuLog("Mali stage3: jobint raw=0x%08X stat=0x%08X js_state=0x%08X mask=0x%08X",
               RawStat, Gta8ReadReg(GpuBase, MALI_JOB_INT_STAT),
               Gta8ReadReg(GpuBase, MALI_JOB_INT_JS_STATE),
               Gta8ReadReg(GpuBase, MALI_JOB_INT_MASK));
    Gta8GpuLog("Mali stage3: js0 status=0x%08X head=0x%08X tail=0x%08X",
               Gta8ReadReg(GpuBase, MALI_JS_STATUS(0)),
               Gta8ReadReg(GpuBase, MALI_JS_HEAD_LO(0)),
               Gta8ReadReg(GpuBase, MALI_JS_TAIL_LO(0)));
    Gta8GpuLog("Mali stage3: gpuint stat=0x%08X fault=0x%08X addr=0x%08X%08X",
               Gta8ReadReg(GpuBase, MALI_GPU_INT_STAT),
               Gta8ReadReg(GpuBase, MALI_GPU_FAULT_STATUS),
               Gta8ReadReg(GpuBase, MALI_GPU_FAULT_ADDRESS_HI),
               Gta8ReadReg(GpuBase, MALI_GPU_FAULT_ADDRESS_LO));
    Gta8GpuLog("Mali stage3: as0 fault=0x%08X addr=0x%08X%08X mmuint=0x%08X",
               Gta8ReadReg(GpuBase, MALI_AS_FAULTSTATUS(0)),
               Gta8ReadReg(GpuBase, MALI_AS_FAULTADDRESS_HI(0)),
               Gta8ReadReg(GpuBase, MALI_AS_FAULTADDRESS_LO(0)),
               Gta8ReadReg(GpuBase, MALI_MMU_INT_STAT));

Cleanup:
    if (GpuBase != NULL)
    {
        Gta8WriteReg(GpuBase, MALI_JOB_INT_MASK, 0);
        Gta8WriteReg(GpuBase, MALI_JOB_INT_CLEAR, 0x00070007UL);
        Gta8WriteReg(GpuBase, MALI_MMU_INT_MASK, 0);
        Gta8WriteReg(GpuBase, MALI_MMU_INT_CLEAR, 0xFFFFFFFFUL);

        if (!Success)
        {
            // Make sure a stuck job chain is stopped before resetting.
            Gta8WriteReg(GpuBase, MALI_JS_COMMAND_NEXT(0), MALI_JS_COMMAND_NOP);
            Gta8WriteReg(GpuBase, MALI_JS_COMMAND(0), MALI_JS_COMMAND_HARD_STOP);
            KeStallExecutionProcessor(10000);
        }

        if (MmuEnabled)
        {
            BOOLEAN Flushed = Gta8MaliMmuFlushMem(GpuBase, 0, 100);
            Gta8WriteReg(GpuBase, MALI_AS_TRANSTAB_LO(0), 0UL);
            Gta8WriteReg(GpuBase, MALI_AS_TRANSTAB_HI(0), 0UL);
            Gta8WriteReg(GpuBase, MALI_AS_MEMATTR_LO(0), 0UL);
            Gta8WriteReg(GpuBase, MALI_AS_MEMATTR_HI(0), 0UL);
            Gta8WriteReg(GpuBase, MALI_AS_TRANSCFG_LO(0), MALI_AS_TRANSCFG_UNMAPPED);
            Gta8WriteReg(GpuBase, MALI_AS_TRANSCFG_HI(0), 0UL);
            BOOLEAN Updated = Gta8MaliMmuCommand(GpuBase, 0, MALI_AS_COMMAND_UPDATE, 100);
            Gta8GpuLog("Mali stage3: MMU disable flush=%u update=%u status=0x%08X",
                       Flushed ? 1u : 0u, Updated ? 1u : 0u,
                       Gta8ReadReg(GpuBase, MALI_AS_STATUS(0)));
        }

        // Always leave the GPU in a clean, reset state before freeing the
        // DMA memory it may still reference.
        Gta8WriteReg(GpuBase, MALI_GPU_INT_MASK, 0);
        Gta8WriteReg(GpuBase, MALI_GPU_INT_CLEAR, MALI_GPU_IRQ_RESET_DONE);
        Gta8WriteReg(GpuBase, MALI_GPU_CMD, MALI_GPU_CMD_SOFT_RESET);
        BOOLEAN ResetDone = FALSE;
        ULONG ResetRaw = 0;
        for (ULONG i = 0; i < 100; ++i)
        {
            ResetRaw = Gta8ReadReg(GpuBase, MALI_GPU_INT_RAWSTAT);
            if (ResetRaw & MALI_GPU_IRQ_RESET_DONE)
            {
                ResetDone = TRUE;
                break;
            }
            KeStallExecutionProcessor(1000);
        }
        Gta8WriteReg(GpuBase, MALI_GPU_INT_CLEAR, 0xFFFFFFFFUL);
        Gta8WriteReg(GpuBase, MALI_GPU_INT_MASK, 0);
        Gta8GpuLog("Mali stage3: cleanup soft_reset done=%u raw=0x%08X",
                   ResetDone ? 1u : 0u, ResetRaw);

        if (PowerOn)
        {
            Gta8WriteReg(GpuBase, MALI_GPU_SHADER_PWROFF_LO, ShaderMask);
            Gta8MaliWaitBitsClear(GpuBase, MALI_GPU_SHADER_PWRTRANS_LO, ShaderMask, 100, &Final);
            Gta8WriteReg(GpuBase, MALI_GPU_TILER_PWROFF_LO, TilerMask);
            Gta8MaliWaitBitsClear(GpuBase, MALI_GPU_TILER_PWRTRANS_LO, TilerMask, 100, &Final);
            Gta8WriteReg(GpuBase, MALI_GPU_L2_PWROFF_LO, L2Mask);
            Gta8MaliWaitBitsClear(GpuBase, MALI_GPU_L2_PWRTRANS_LO, L2Mask, 100, &Final);
            Gta8GpuLog("Mali stage3: cores powered off");
        }
    }

    if (Mem != NULL)
    {
        MmFreeContiguousMemory(Mem);
    }

    Gta8GpuLog("Mali stage3: done success=%u", Success ? 1u : 0u);
}

static
VOID
Gta8TestMaliRender(
    _In_ PUCHAR GpuBase)
{
    PVOID Mem = NULL;
    ULONG64 PhysBase = 0;
    ULONG ShaderPresentLo = 0;
    ULONG ShaderPresentHi = 0;
    ULONG TilerPresentLo = 0;
    ULONG L2PresentLo = 0;
    ULONG CoreMask = 0;
    ULONG ShaderMask = 0;
    ULONG TilerMask = 0;
    ULONG L2Mask = 0;
    BOOLEAN PowerOn = FALSE;
    BOOLEAN MmuEnabled = FALSE;
    BOOLEAN Success = FALSE;
    ULONG Final = 0;

    Gta8GpuLog("Mali stage4: begin render test");

    ShaderPresentLo = Gta8ReadReg(GpuBase, MALI_GPU_SHADER_PRESENT_LO);
    ShaderPresentHi = Gta8ReadReg(GpuBase, MALI_GPU_SHADER_PRESENT_HI);
    TilerPresentLo = Gta8ReadReg(GpuBase, MALI_GPU_TILER_PRESENT_LO);
    L2PresentLo = Gta8ReadReg(GpuBase, MALI_GPU_L2_PRESENT_LO);

    if (L2PresentLo == 1UL)
    {
        CoreMask = 0xFFFFFFFFUL;
    }
    else
    {
        CoreMask = ~(L2PresentLo - 1UL) & (L2PresentLo - 2UL);
    }
    ShaderMask = ShaderPresentLo & CoreMask;
    TilerMask = TilerPresentLo;
    L2Mask = L2PresentLo & CoreMask;

    // Allocate physically contiguous, uncached memory for page tables and the
    // 64 KiB render blob (shaders, descriptors, jobs, tiler heap and RT).
    PHYSICAL_ADDRESS Low;
    PHYSICAL_ADDRESS High;
    PHYSICAL_ADDRESS Boundary;
    Low.QuadPart = 0;
    High.QuadPart = (LONGLONG)0x000000FFFFFFFFFFULL;
    Boundary.QuadPart = 0;
    Mem = MmAllocateContiguousMemorySpecifyCache(
        MALI_STAGE4_TOTAL_PAGES * MALI_TEST_PAGE_SIZE,
        Low, High, Boundary, MmNonCached);
    if (Mem == NULL)
    {
        Gta8GpuLog("Mali stage4: MmAllocateContiguousMemorySpecifyCache failed");
        goto Cleanup;
    }
    RtlZeroMemory(Mem, MALI_STAGE4_TOTAL_PAGES * MALI_TEST_PAGE_SIZE);
    PhysBase = MmGetPhysicalAddress(Mem).QuadPart & ~0xFFFULL;
    Gta8GpuLog("Mali stage4: mem virt=%p phys=0x%08X%08X pages=%u blob=0x%X",
               Mem, (ULONG)(PhysBase >> 32), (ULONG)PhysBase,
               MALI_STAGE4_TOTAL_PAGES, GTA8_STAGE4_BLOB_SIZE);

    volatile ULONG64 *L0 = (volatile ULONG64 *)((PUCHAR)Mem + 0 * MALI_TEST_PAGE_SIZE);
    volatile ULONG64 *L1 = (volatile ULONG64 *)((PUCHAR)Mem + 1 * MALI_TEST_PAGE_SIZE);
    volatile ULONG64 *L2 = (volatile ULONG64 *)((PUCHAR)Mem + 2 * MALI_TEST_PAGE_SIZE);
    volatile ULONG64 *L3 = (volatile ULONG64 *)((PUCHAR)Mem + 3 * MALI_TEST_PAGE_SIZE);

    ULONG64 LeafFlags = MALI_PTE_TYPE_BLOCK | MALI_PTE_HAP_READ |
                        MALI_PTE_HAP_WRITE | MALI_PTE_SH_OS;
    ULONG64 PteL1 = ((PhysBase + 1 * MALI_TEST_PAGE_SIZE) & MALI_PTE_ADDR_MASK) | MALI_PTE_TYPE_TABLE;
    ULONG64 PteL2 = ((PhysBase + 2 * MALI_TEST_PAGE_SIZE) & MALI_PTE_ADDR_MASK) | MALI_PTE_TYPE_TABLE;
    ULONG64 PteL3 = ((PhysBase + 3 * MALI_TEST_PAGE_SIZE) & MALI_PTE_ADDR_MASK) | MALI_PTE_TYPE_TABLE;

    WRITE_REGISTER_ULONG64((volatile ULONG64 *)&L0[0], PteL1);
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)&L1[1], PteL2);
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)&L2[0], PteL3);
    for (ULONG Page = 0; Page < MALI_STAGE4_BLOB_PAGES; ++Page)
    {
        ULONG64 Pte = ((PhysBase + (MALI_STAGE4_PT_PAGES + Page) * MALI_TEST_PAGE_SIZE) &
                       MALI_PTE_ADDR_MASK) | LeafFlags;
        WRITE_REGISTER_ULONG64((volatile ULONG64 *)&L3[Page], Pte);
    }
    for (ULONG Page = 0; Page < MALI_STAGE4_HEAP_PAGES; ++Page)
    {
        ULONG64 Pte = ((PhysBase + (MALI_STAGE4_PT_PAGES + MALI_STAGE4_BLOB_PAGES + Page) *
                       MALI_TEST_PAGE_SIZE) & MALI_PTE_ADDR_MASK) | LeafFlags;
        WRITE_REGISTER_ULONG64((volatile ULONG64 *)&L3[MALI_STAGE4_HEAP_L3_INDEX + Page], Pte);
    }

    // Map the generated blob at GPU VA 0x40000000.
    RtlCopyMemory((PUCHAR)Mem + MALI_STAGE4_PT_PAGES * MALI_TEST_PAGE_SIZE,
                  Gta8Stage4Blob, GTA8_STAGE4_BLOB_SIZE);
    KeMemoryBarrier();

    // Power on L2, shader cores and tiler.
    Gta8WriteReg(GpuBase, MALI_GPU_JM_CONFIG, 0xFUL << 16);
    Gta8WriteReg(GpuBase, MALI_GPU_L2_PWRON_LO, L2Mask);
    BOOLEAN L2Ready = Gta8MaliWaitBitsEqual(GpuBase, MALI_GPU_L2_READY_LO, L2Mask, L2Mask, 100, &Final);
    ULONG L2ReadyVal = Final;
    Gta8WriteReg(GpuBase, MALI_GPU_SHADER_PWRON_LO, ShaderMask);
    BOOLEAN ShaderReady = Gta8MaliWaitBitsEqual(GpuBase, MALI_GPU_SHADER_READY_LO, ShaderMask, ShaderMask, 100, &Final);
    ULONG ShaderReadyVal = Final;
    Gta8WriteReg(GpuBase, MALI_GPU_TILER_PWRON_LO, TilerMask);
    BOOLEAN TilerReady = Gta8MaliWaitBitsEqual(GpuBase, MALI_GPU_TILER_READY_LO, TilerMask, TilerMask, 100, &Final);
    ULONG TilerReadyVal = Final;
    Gta8GpuLog("Mali stage4: power l2=%u(0x%X) shader=%u(0x%X) tiler=%u(0x%X)",
               L2Ready ? 1u : 0u, L2ReadyVal,
               ShaderReady ? 1u : 0u, ShaderReadyVal,
               TilerReady ? 1u : 0u, TilerReadyVal);
    if (!(L2Ready && ShaderReady && TilerReady))
    {
        goto Cleanup;
    }
    PowerOn = TRUE;

    // Program AS0 with ARM MALI LPAE tables (blob pages mapped at 0x40000000).
    Gta8WriteReg(GpuBase, MALI_MMU_INT_MASK, 0);
    Gta8WriteReg(GpuBase, MALI_MMU_INT_CLEAR, 0xFFFFFFFFUL);
    Gta8WriteReg(GpuBase, MALI_MMU_INT_CLEAR, 0xFFFFFFFFUL);
    if (!Gta8MaliMmuFlushMem(GpuBase, 0, 100))
    {
        Gta8GpuLog("Mali stage4: MMU pre-enable FLUSH_MEM failed AS_STATUS=0x%08X",
                   Gta8ReadReg(GpuBase, MALI_AS_STATUS(0)));
        goto Cleanup;
    }

    ULONG64 Transtab = PhysBase | 3ULL | (1ULL << 2);
    ULONG64 Memattr = 0x00888D88ULL;
    Gta8WriteReg(GpuBase, MALI_AS_TRANSTAB_LO(0), (ULONG)Transtab);
    Gta8WriteReg(GpuBase, MALI_AS_TRANSTAB_HI(0), (ULONG)(Transtab >> 32));
    Gta8WriteReg(GpuBase, MALI_AS_MEMATTR_LO(0), (ULONG)Memattr);
    Gta8WriteReg(GpuBase, MALI_AS_MEMATTR_HI(0), (ULONG)(Memattr >> 32));
    Gta8WriteReg(GpuBase, MALI_AS_TRANSCFG_LO(0), 0UL);
    Gta8WriteReg(GpuBase, MALI_AS_TRANSCFG_HI(0), 0UL);
    if (!Gta8MaliMmuCommand(GpuBase, 0, MALI_AS_COMMAND_UPDATE, 100))
    {
        Gta8GpuLog("Mali stage4: MMU UPDATE(enable) failed AS_STATUS=0x%08X",
                   Gta8ReadReg(GpuBase, MALI_AS_STATUS(0)));
        goto Cleanup;
    }
    MmuEnabled = TRUE;

    // Submit vertex+tiler chain on JS1. The fragment job reads the tiler
    // heap, so wait for the vertex+tiler chain to finish before submitting
    // the fragment job on JS0 (Mesa gets this ordering from implicit BO
    // fences in the kernel).
    Gta8WriteReg(GpuBase, MALI_JOB_INT_MASK, 0);
    Gta8WriteReg(GpuBase, MALI_JOB_INT_CLEAR, 0x00070007UL);
    ULONG Js0CmdNext = Gta8ReadReg(GpuBase, MALI_JS_COMMAND_NEXT(0));
    ULONG Js1CmdNext = Gta8ReadReg(GpuBase, MALI_JS_COMMAND_NEXT(1));
    if (Js0CmdNext != 0 || Js1CmdNext != 0)
    {
        Gta8GpuLog("Mali stage4: JS not idle js0_next=0x%08X js1_next=0x%08X",
                   Js0CmdNext, Js1CmdNext);
        goto Cleanup;
    }

    ULONG Cfg = 0UL |
                MALI_JS_CONFIG_THREAD_PRI(8) |
                MALI_JS_CONFIG_START_FLUSH_CLEAN_INVALIDATE |
                MALI_JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE |
                MALI_JS_CONFIG_JOB_CHAIN_FLAG |
                MALI_JS_CONFIG_ENABLE_FLUSH_REDUCTION;
    ULONG64 VtcHead = GTA8_STAGE4_GPU_BASE + GTA8_STAGE4_VERTEX_JOB_OFFSET;
    ULONG64 FragHead = GTA8_STAGE4_GPU_BASE + GTA8_STAGE4_FRAG_JOB_OFFSET;
    ULONG FlushId1 = Gta8ReadReg(GpuBase, 0x0038UL);
    Gta8WriteReg(GpuBase, MALI_JS_HEAD_NEXT_LO(1), (ULONG)(VtcHead & 0xFFFFFFFFULL));
    Gta8WriteReg(GpuBase, MALI_JS_HEAD_NEXT_HI(1), (ULONG)(VtcHead >> 32));
    Gta8WriteReg(GpuBase, MALI_JS_AFFINITY_NEXT_LO(1), ShaderPresentLo);
    Gta8WriteReg(GpuBase, MALI_JS_AFFINITY_NEXT_HI(1), ShaderPresentHi);
    Gta8WriteReg(GpuBase, MALI_JS_CONFIG_NEXT(1), Cfg);
    Gta8WriteReg(GpuBase, MALI_JS_FLUSH_ID_NEXT(1), FlushId1);
    Gta8WriteReg(GpuBase, MALI_JS_COMMAND_NEXT(1), MALI_JS_COMMAND_START);

    ULONG RawStat = 0;
    for (ULONG i = 0; i < 2000; ++i)
    {
        RawStat = Gta8ReadReg(GpuBase, MALI_JOB_INT_RAWSTAT);
        if (((RawStat & (1UL << 1)) != 0) ||
            ((RawStat & MALI_JOB_INT_ERR_SLOTS) != 0))
        {
            break;
        }
        KeStallExecutionProcessor(1000);
    }
    BOOLEAN VtcDone = (RawStat & (1UL << 1)) != 0;
    BOOLEAN VtcErr = (RawStat & MALI_JOB_INT_ERR_SLOTS) != 0;
    volatile ULONG *Heap = (volatile ULONG *)((PUCHAR)Mem +
        (MALI_STAGE4_PT_PAGES + MALI_STAGE4_BLOB_PAGES) * MALI_TEST_PAGE_SIZE);
    Gta8GpuLog("Mali stage4: vtc done=%u raw=0x%08X js1_status=0x%08X heap=%08X %08X %08X %08X",
               VtcDone ? 1u : 0u, RawStat,
               Gta8ReadReg(GpuBase, MALI_JS_STATUS(1)),
               Heap[0], Heap[1], Heap[2], Heap[3]);
    if (!VtcDone || VtcErr)
    {
        goto SkipFrag;
    }

    ULONG FlushId0 = Gta8ReadReg(GpuBase, 0x0038UL);
    Gta8WriteReg(GpuBase, MALI_JS_HEAD_NEXT_LO(0), (ULONG)(FragHead & 0xFFFFFFFFULL));
    Gta8WriteReg(GpuBase, MALI_JS_HEAD_NEXT_HI(0), (ULONG)(FragHead >> 32));
    Gta8WriteReg(GpuBase, MALI_JS_AFFINITY_NEXT_LO(0), ShaderPresentLo);
    Gta8WriteReg(GpuBase, MALI_JS_AFFINITY_NEXT_HI(0), ShaderPresentHi);
    Gta8WriteReg(GpuBase, MALI_JS_CONFIG_NEXT(0), Cfg);
    Gta8WriteReg(GpuBase, MALI_JS_FLUSH_ID_NEXT(0), FlushId0);
    Gta8WriteReg(GpuBase, MALI_JS_COMMAND_NEXT(0), MALI_JS_COMMAND_START);
    Gta8GpuLog("Mali stage4: submitted vtc=0x%08X%08X frag=0x%08X%08X cfg=0x%08X flush=%u/%u",
               (ULONG)(VtcHead >> 32), (ULONG)VtcHead,
               (ULONG)(FragHead >> 32), (ULONG)FragHead,
               Cfg, FlushId1, FlushId0);

    for (ULONG i = 0; i < 2000; ++i)
    {
        RawStat = Gta8ReadReg(GpuBase, MALI_JOB_INT_RAWSTAT);
        if (((RawStat & (1UL << 0)) != 0) ||
            ((RawStat & MALI_JOB_INT_ERR_SLOTS) != 0))
        {
            break;
        }
        KeStallExecutionProcessor(1000);
    }
SkipFrag:
    BOOLEAN Done0 = (RawStat & (1UL << 0)) != 0;
    BOOLEAN Done1 = (RawStat & (1UL << 1)) != 0;
    BOOLEAN Err = (RawStat & MALI_JOB_INT_ERR_SLOTS) != 0;

    volatile ULONG *Rt = (volatile ULONG *)((PUCHAR)Mem +
        MALI_STAGE4_PT_PAGES * MALI_TEST_PAGE_SIZE + GTA8_STAGE4_RT_OFFSET);
    ULONG GoodPixels = 0;
    ULONG NonZeroPixels = 0;
    ULONG FirstPixel = 0;
    for (ULONG i = 0; i < MALI_STAGE4_PIXELS; ++i)
    {
        ULONG Value = READ_REGISTER_ULONG((volatile ULONG *)&Rt[i]);
        if (i == 0)
        {
            FirstPixel = Value;
        }
        if (Value == MALI_STAGE4_RED_PIXEL)
        {
            ++GoodPixels;
        }
        if (Value != 0)
        {
            ++NonZeroPixels;
        }
    }
    ULONG CenterPixel = READ_REGISTER_ULONG(
        (volatile ULONG *)&Rt[(GTA8_STAGE4_RT_HEIGHT / 2) * GTA8_STAGE4_RT_WIDTH +
                              (GTA8_STAGE4_RT_WIDTH / 2)]);
    ULONG LastPixel = READ_REGISTER_ULONG(
        (volatile ULONG *)&Rt[MALI_STAGE4_PIXELS - 1]);

    Success = Done0 && Done1 && !Err && (GoodPixels == MALI_STAGE4_PIXELS);
    Gta8GpuLog("Mali stage4: result done0=%u done1=%u err=%u success=%u",
               Done0 ? 1u : 0u, Done1 ? 1u : 0u, Err ? 1u : 0u,
               Success ? 1u : 0u);
    Gta8GpuLog("Mali stage4: pixels good=%u/%u nonzero=%u first=0x%08X center=0x%08X last=0x%08X",
               GoodPixels, MALI_STAGE4_PIXELS, NonZeroPixels,
               FirstPixel, CenterPixel, LastPixel);
    volatile ULONG *Pos = (volatile ULONG *)((PUCHAR)Mem +
        MALI_STAGE4_PT_PAGES * MALI_TEST_PAGE_SIZE + GTA8_STAGE4_POSBUF_OFFSET);
    Gta8GpuLog("Mali stage4: posbuf %08X %08X %08X %08X | %08X %08X %08X %08X | %08X %08X %08X %08X",
               Pos[0], Pos[1], Pos[2], Pos[3],
               Pos[4], Pos[5], Pos[6], Pos[7],
               Pos[8], Pos[9], Pos[10], Pos[11]);
    Gta8GpuLog("Mali stage4: jobint raw=0x%08X stat=0x%08X js_state=0x%08X mask=0x%08X",
               RawStat, Gta8ReadReg(GpuBase, MALI_JOB_INT_STAT),
               Gta8ReadReg(GpuBase, MALI_JOB_INT_JS_STATE),
               Gta8ReadReg(GpuBase, MALI_JOB_INT_MASK));
    Gta8GpuLog("Mali stage4: js0 status=0x%08X head=0x%08X tail=0x%08X",
               Gta8ReadReg(GpuBase, MALI_JS_STATUS(0)),
               Gta8ReadReg(GpuBase, MALI_JS_HEAD_LO(0)),
               Gta8ReadReg(GpuBase, MALI_JS_TAIL_LO(0)));
    Gta8GpuLog("Mali stage4: js1 status=0x%08X head=0x%08X tail=0x%08X",
               Gta8ReadReg(GpuBase, MALI_JS_STATUS(1)),
               Gta8ReadReg(GpuBase, MALI_JS_HEAD_LO(1)),
               Gta8ReadReg(GpuBase, MALI_JS_TAIL_LO(1)));
    Gta8GpuLog("Mali stage4: gpuint stat=0x%08X fault=0x%08X addr=0x%08X%08X",
               Gta8ReadReg(GpuBase, MALI_GPU_INT_STAT),
               Gta8ReadReg(GpuBase, MALI_GPU_FAULT_STATUS),
               Gta8ReadReg(GpuBase, MALI_GPU_FAULT_ADDRESS_HI),
               Gta8ReadReg(GpuBase, MALI_GPU_FAULT_ADDRESS_LO));
    Gta8GpuLog("Mali stage4: as0 fault=0x%08X addr=0x%08X%08X mmuint=0x%08X",
               Gta8ReadReg(GpuBase, MALI_AS_FAULTSTATUS(0)),
               Gta8ReadReg(GpuBase, MALI_AS_FAULTADDRESS_HI(0)),
               Gta8ReadReg(GpuBase, MALI_AS_FAULTADDRESS_LO(0)),
               Gta8ReadReg(GpuBase, MALI_MMU_INT_STAT));

Cleanup:
    if (GpuBase != NULL)
    {
        Gta8WriteReg(GpuBase, MALI_JOB_INT_MASK, 0);
        Gta8WriteReg(GpuBase, MALI_JOB_INT_CLEAR, 0x00070007UL);
        Gta8WriteReg(GpuBase, MALI_MMU_INT_MASK, 0);
        Gta8WriteReg(GpuBase, MALI_MMU_INT_CLEAR, 0xFFFFFFFFUL);

        if (!Success)
        {
            Gta8WriteReg(GpuBase, MALI_JS_COMMAND_NEXT(0), MALI_JS_COMMAND_NOP);
            Gta8WriteReg(GpuBase, MALI_JS_COMMAND(0), MALI_JS_COMMAND_HARD_STOP);
            Gta8WriteReg(GpuBase, MALI_JS_COMMAND_NEXT(1), MALI_JS_COMMAND_NOP);
            Gta8WriteReg(GpuBase, MALI_JS_COMMAND(1), MALI_JS_COMMAND_HARD_STOP);
            KeStallExecutionProcessor(10000);
        }

        if (MmuEnabled)
        {
            BOOLEAN Flushed = Gta8MaliMmuFlushMem(GpuBase, 0, 100);
            Gta8WriteReg(GpuBase, MALI_AS_TRANSTAB_LO(0), 0UL);
            Gta8WriteReg(GpuBase, MALI_AS_TRANSTAB_HI(0), 0UL);
            Gta8WriteReg(GpuBase, MALI_AS_MEMATTR_LO(0), 0UL);
            Gta8WriteReg(GpuBase, MALI_AS_MEMATTR_HI(0), 0UL);
            Gta8WriteReg(GpuBase, MALI_AS_TRANSCFG_LO(0), MALI_AS_TRANSCFG_UNMAPPED);
            Gta8WriteReg(GpuBase, MALI_AS_TRANSCFG_HI(0), 0UL);
            BOOLEAN Updated = Gta8MaliMmuCommand(GpuBase, 0, MALI_AS_COMMAND_UPDATE, 100);
            Gta8GpuLog("Mali stage4: MMU disable flush=%u update=%u status=0x%08X",
                       Flushed ? 1u : 0u, Updated ? 1u : 0u,
                       Gta8ReadReg(GpuBase, MALI_AS_STATUS(0)));
        }

        Gta8WriteReg(GpuBase, MALI_GPU_INT_MASK, 0);
        Gta8WriteReg(GpuBase, MALI_GPU_INT_CLEAR, MALI_GPU_IRQ_RESET_DONE);
        Gta8WriteReg(GpuBase, MALI_GPU_CMD, MALI_GPU_CMD_SOFT_RESET);
        BOOLEAN ResetDone = FALSE;
        ULONG ResetRaw = 0;
        for (ULONG i = 0; i < 100; ++i)
        {
            ResetRaw = Gta8ReadReg(GpuBase, MALI_GPU_INT_RAWSTAT);
            if (ResetRaw & MALI_GPU_IRQ_RESET_DONE)
            {
                ResetDone = TRUE;
                break;
            }
            KeStallExecutionProcessor(1000);
        }
        Gta8WriteReg(GpuBase, MALI_GPU_INT_CLEAR, 0xFFFFFFFFUL);
        Gta8WriteReg(GpuBase, MALI_GPU_INT_MASK, 0);
        Gta8GpuLog("Mali stage4: cleanup soft_reset done=%u raw=0x%08X",
                   ResetDone ? 1u : 0u, ResetRaw);

        if (PowerOn)
        {
            Gta8WriteReg(GpuBase, MALI_GPU_SHADER_PWROFF_LO, ShaderMask);
            Gta8MaliWaitBitsClear(GpuBase, MALI_GPU_SHADER_PWRTRANS_LO, ShaderMask, 100, &Final);
            Gta8WriteReg(GpuBase, MALI_GPU_TILER_PWROFF_LO, TilerMask);
            Gta8MaliWaitBitsClear(GpuBase, MALI_GPU_TILER_PWRTRANS_LO, TilerMask, 100, &Final);
            Gta8WriteReg(GpuBase, MALI_GPU_L2_PWROFF_LO, L2Mask);
            Gta8MaliWaitBitsClear(GpuBase, MALI_GPU_L2_PWRTRANS_LO, L2Mask, 100, &Final);
            Gta8GpuLog("Mali stage4: cores powered off");
        }
    }

    if (Mem != NULL)
    {
        MmFreeContiguousMemory(Mem);
    }

    Gta8GpuLog("Mali stage4: done success=%u", Success ? 1u : 0u);
}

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

    Gta8TestMaliMmuAndJob(GpuBase);
    Gta8TestMaliRender(GpuBase);

    Gta8GpuLog("Mali probe: done");

Exit:
    if (GpuBase != NULL) { MmUnmapIoSpace(GpuBase, GTA8_GPU_MMIO_SIZE); }
    if (GpuApbBase != NULL) { MmUnmapIoSpace(GpuApbBase, GTA8_GPU_APB_SIZE); }
    if (PmuBase != NULL) { MmUnmapIoSpace(PmuBase, GTA8_PMU_APB_SIZE); }
    if (AonBase != NULL) { MmUnmapIoSpace(AonBase, GTA8_AON_APB_SIZE); }
}
