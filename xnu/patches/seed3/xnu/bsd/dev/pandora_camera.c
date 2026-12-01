/*
 * NEZHA camera subsystem: Stage C-1/C-2a/C-2b-p/C-2b-w0 read-only diagnostics,
 * plus the Stage C-2b-w1 GDSC/AHB bring-up probe (writes three CAMCC
 * registers, verifies each step, then rolls them all back).
 *
 * What this does and does NOT do (so the next agent is not misled):
 *
 *   YES (mode 1):
 *     - Map CAMCC / BDISTMCLKCC / TLMM / CCI0-2 (never GCC: other drivers own that
 *       aperture; mapping it twice and unmapping raced the GPU/touch workers and
 *       restarted the kernel -- see the control/no-control A/B in the log).
 *     - Read the CCI master timing registers per DT fast-mode values, and each
 *       sensor's strap: cell index, CCI master, CSIPHY index, MCLK + reset TLMM
 *       pin numbers (DT gpios), and its RPMh / GPIO rail voltages.
 *     - Print the CCI pin mux state (TLMM CTL for all 12 CCI SDA/SCL pins and
 *       the 4 sensor MCLK/reset pins).
 *     - C-2b-p: read the upstream Kaanapali CAMCC / CAMBISTMCLKCC clock offsets
 *       one register per printf, after every C-2a line has been printed.
 *     - C-2b-w0: read CCI0 hw-version / IRQ / queue status and CAMCC CFG_GDSCR
 *       read-only, so the pre-write state is in the same log.
 *     - C-2b-w1: enable TITAN_TOP GDSC (0x21334), CORE_AHB (0x21348) and
 *       CAM_TOP_AHB (0x2137c), each with a bounded status poll and A/B prints,
 *       then roll back in reverse order and bounded-poll POWER_DOWN_COMPLETE.
 *       These were the first MMIO writes in this file. See
 *       CAMERA_C2B_WRITE_SEQUENCE.md 閹?/閹? and CAMERA_C2BW1_RESULT.md 閹?.
 *       Verdict compares GDSCR *control bits only* ([23:0]); the high byte is
 *       live hardware status and never reads back what was written. A CORE_AHB
 *       enable bit that does not stick is printed as an unresolved observation,
 *       never silently folded into a success.
 *     - C-2b-w2: while that GDSC is still up, read the CCI0 RCG state
 *       (CMD/CFG/M/N/D) and write ONLY the CCI0 branch CBCR BIT(0), poll
 *       CLK_OFF, print its own A/B result and restore the CBCR. On this board
 *       that write ALSO clears CMD_ROOT_OFF in hardware (HW_CLK_CTRL mode);
 *       the RCG does NOT stay parked, and its clock is XO/div1, not 37.5 MHz
 *       -- see CAMERA_C2BW2_RESULT.md 閹?. No PLL, RCG rate, rail, GPIO or CCI
 *       queue word is touched.
 *     - C-2b-w3: read-only. Print the full CMD_RCGR / CFG_RCGR before, after
 *       and after rollback, check whether the root re-parked, snapshot the CCI0
 *       controller registers while the branch is on, and cross-check CMD_RCGR
 *       once the GDSC is off. A "LEFTOVER" result means the probe changed CCI0
 *       RCG state and must be reported as such, not hidden by restored=yes.
 *   NO:
 *     - It never votes RPMh rails, never drives the GPIO regulators, never
 *       clocks the sensors, never writes a PLL, never writes RCG M/N/D registers, never issues a
 *       CCI transaction, never touches CSIPHY / CSID / IFE, never reserves
 *       SMMU, never unmaps camera regions.
 *     - C-2b-w2 is the FIRST exception to "never enables a CCI branch": it
 *       writes CCI0 CBCR (0x21268) BIT(0), polls CLK_OFF, prints the A/B and
 *       restores the exact pre-write value. No I2C transaction follows.
 *     - C-2b-w5 is the FIRST exception to "never writes an RCG": it switches
 *       the CCI0 RCG source from XO to PLL0_OUT_EVEN/16 (37.5 MHz) by writing
 *       CFG_RCGR (SRC_SEL=2 + SRC_DIV=16, HW_CLK_CTRL kept) and CMD_RCGR
 *       CMD_UPDATE, polls, then rolls the RCG back in reverse and re-parks the
 *       root. It still writes no PLL, no RCG M/N, no rail/GPIO/CCI transaction.
 *     - C-2b-w6 diagnoses w5's CMD_UPDATE non-ack. It writes the same CCI0
 *       RCG registers (CFG_RCGR / CMD_RCGR / CBCR) to test four hypotheses
 *       (explicit CMD_UPDATE clear, CMD_UPDATE without HW_CLK_CTRL, branch
 *       off->on reload, PLL0 output-enable dump) and rolls back in reverse.
 *       It still writes no PLL, no RCG M/N, no rail/GPIO/CCI transaction.
 *     - C-2b-w7 (Path A) probes the I2C bus on the existing XO/div1 clock.
 *       It writes the CCI0 branch CBCR, CCI timing registers (19.2 MHz
 *       Standard), CCI queue/IRQ registers, and issues chip-ID reads to the
 *       two CCI0 sensors. It restores timing and rolls back. It still writes
 *       no PLL, no RCG M/N, no rail/GPIO. This is the zero-risk path: no
 *       PLL output enable is attempted until w7 proves the bus works.
 *     - C-2b-w9 adds sensor power-up (RPMh votes + TLMM GPIO enables + MCLK)
 *       and chip-ID reads. It writes RPMh rails via pandora_rpmh_resource
 *       (proven interface) and TLMM GPIO config/level registers (replicating
 *       pt_gpio). This is the first probe that touches power rails -- the
 *       rollback disables all votes and restores pin states. Still no PLL,
 *       no RCG M/N, no sensor register writes beyond chip-ID reads.
 *   Mode 2 is identical to mode 1 for now: per-sensor address + power
 *   bring-up is gated on vendor data the board DT does not carry. Do not
 *   "extend" this driver further without filling those unknowns first.
 *
 * Why Stage C-1 is a diagnostic and not a "sensor probe":
 *
 *   The live DT (device/private/phone/live.dtb, fetched 2026-10-21) describes
 *   the camera subsystem as follows. It is the ONLY hardware source here;
 *   do not trust generic IMX800 assumptions.
 *
 *     - Six sensors/actuators/EEPROMs are children of THREE CCI
 *       controllers, not of the QUPv3 GENI buses this tree already drives
 *       (pandora_touch / pandora_amp_tas use wrapper 4 / 3 SE0):
 *         CCI0  qcom,cci @ 0x941b000 (reg 0x1000, CCI0, INT 426)
 *          + qcom,cam-sensor0 (wide)   cci-master=1, csiphy0, MCLK gpio89,  rst gpio106
 *          + qcom,actuator0 / eeprom0  (same gpios)
 *          + qcom,cam-sensor3 (tele)   cci-master=0, csiphy3, MCLK gpio92,  rst gpio105
 *          + qcom,actuator3 / zoom3 / eeprom3
 *         CCI1  qcom,cci @ 0x941c000 (INT 427) -- no sensor children in DT
 *         CCI2  qcom,cci @ 0x941d000 (INT 428) -- no sensor children in DT
 *       CCI clock: 37.5 MHz (DT clock-rates 37500000), source cci_*_clk_src
 *       from CAMCC (clock-controller@0x956d000, qcom,canoe-camcc).
 *       Sensor clock: "cam_clk" 19.2 MHz (DT clock-rates 0x124f800) from
 *       BDISTMCLKCC (clock-controller@0x1760000, qcom,canoe-cambistmclkcc).
 *       CCI I2C pins (TLMM, DT pinctrl):
 *         CCI0 master 0: SDA gpio109 / SCL gpio110
 *         CCI0 master 1: SDA gpio111 / SCL gpio112
 *         CCI1 master 0: SDA gpio113 / SCL gpio114, master 1: gpio107 / gpio160
 *         CCI2 master 0: SDA gpio108 / SCL gpio149, master 1: gpio115 / gpio116
 *
 *     - The sensor rails are split across GPIO regulators and RPMh VRM.
 *       Wide (sensor0): cam_vana / cam_v_custom1 / cam_vdig / cam_vaf are
 *       GPIO regulators (TLMM gpios 107 / 116), cam_vio is RPMh L5M_E1
 *       (1.8 V), cam_bob / cam_bob2 are RPMh B1B_E0 / B2B_E0 BOBs.
 *       Tele (sensor3): cam_vana / cam_vdig are GPIO regulators (gpio113),
 *       cam_vio is L5M_E1, bob2 is B2B_E0, vaf / custom1 are L5N_E1 / L3N_E1.
 *       (Verified by resolving each *-supply phandle to its regulator node.)
 *
 *     - The unknowns that make a real probe unsafe to guess:
 *       * Sensor I2C slave addresses are NOT in this DT (no slave-addr
 *         property on any cam-sensor / actuator / eeprom node). They live in
 *         the vendor camera config. Without them, "read ID at 0x1a" (as the
 *         CAMERA_DRIVER_HANDOFF skeleton suggested) is a coin flip.
 *       * The sensor model is not named (cell-index 0 = "wide", 3 = "tele"
 *         by position DT only). Do not assume IMX800 and write its init
 *         table blindly.
 *       * CCI master programming (TRDHLD/TBUF/THD, TSU, TLOW, THIGH per
 *         master), CAMCC clock branch enables, and the BDISTMCLKCC cam_clk
 *       RCG values are not in this tree yet; gcc-kaanapali equivalents for
 *       the camera CCs must be read from the right clock driver first.
 *       * CSIPHY V2.4.0 (6 lanes 0x9523000..0x952d000), CSID1080
 *       (0x9253000..0x9273000), IFE (0x9151000..) and cam_smmu are Stage
 *         C-2+ and are deliberately untouched here.
 *
 *   C-2a adds the per-master CCI timing-register dump (offsets 0x100..0x210 from
 *   upstream camss-cci.c, validated field-for-field against the live DT
 *   qcom,i2c_fast_mode children). It is still read-only and powers nothing.
 *   C-2b-p adds a read-only probe of the upstream Kaanapali CAMCC /
 *   CAMBISTMCLKCC clock offsets (table and evidence in
 *   CAMERA_C2B_CLOCK_INPUTS.md). "canoe" and "kaanapali" are the same SM8850;
 *   this board's DT clock IDs (CCI 14/15..18/19, MCLK 2/6/8/10), the 37.5 MHz
 *   and 19.2 MHz rates and the /proc/iomem windows all match the upstream
 *   driver. The probe is the step that confirms those offsets are readable
 *   here; it still writes nothing.
 *
 *   C-2b-w1 is deliberately narrow. This board's DT puts CCI0/1/2 in the
 *   CAM_CC_TITAN_TOP_GDSC power domain (power-domains = <&camcc 5>) while the
 *   CAMCC node itself has no parent power-domain, so bringing up the GDSC and
 *   the two AHB branches needs no RPMh rail vote and touches no sensor pin.
 *   Upstream gdsc.c polls CFG_GDSCR (0x21338) bit 16 for POWER_UP_COMPLETE,
 *   NOT GDSCR bit 31; clk-branch.c polls CBCR bit 31 (CLK_OFF) clearing,
 *   except CORE_AHB which is BRANCH_HALT_DELAY and has no halt bit.
 *   Full C-2b (power + CCI read-ID) stays gated: RPMh vote sequencing,
 *   MCLK/reset mux values, the CCI address-then-read encoding, the RCG rate
 *   handshake and the real sensor chip-ID registers are still unresolved.
 *
 * Boot args:
 *   pandora_camera=<level>   default 0 (off).
 *     1 = driver self-check (wide/tele power_up + CCI0 chip-ID read).
 *     2 = + init-table replay (wide/tele), the verified Android settings.
 *     3 = + QUP I2C power-up-only sequence for ultra/front (front gpio3,
 *         ultra gpio7 reset; PM8010 LDO votes; no I2C traffic). This stays a
 *         pure uf power-up test -- it does NOT also replay wide/tele.
 *   Nothing else is gated by this file.
 *   pandora_tpg=1  independent CAMSS TPG P0 resource bring-up (GDSC/PLL/RCG/
 *     CBCR + read TPG/CSID/VFE HW version, then reverse power-down). It does
 *     NOT run the sensor path above and touches no rail/GPIO/CCI; the two GCC
 *     camera AXI branches are deliberately skipped (direction C). This is a
 *     separate flag, not a new pandora_camera level. See CAMERA_L2_CAMCC_P0
 *     閹?2. Use a cmdline that swaps pandora_camera=1 for pandora_tpg=1.
 *   Use the 11-04 user-verified cmdline baseline plus this flag
 *   (cmdline-good-plus-camera-reboot90.txt, 603/608 B). The older camera-only
 *   cmdline (cmdline-camera-reboot90.txt) crash-loops SpringBoard at 49 s for
 *   unrelated reasons -- see DESKTOP_BOOT_RECOVERY.md. A single-variable A/B
 *   confirmed this flag is compatible with the good cmdline (1 exec / 0 CRASH).
 *   Do not report camera results from a boot that never reached the desktop.
 *   pandora_camera_delay=<s> seconds to wait before mapping anything, so a
 *   rail that settles late can be told from a rail nobody enables in iOS.
 *   pandora_steps=<ms>       before the first access to each MMIO region and
 *   before each C-2b-w1 write group, print its name and wait ms (as
 *   pandora_touch). A hang leaves the name of the last attempted step.
 *
 * Sources: live DT as above; GCC CAMCC / BDISTMCLKCC register offsets are
 * NOT yet verified here -- this file only reads CBCR / RCG state registers
 * through the same GCC offsets the other pandora drivers use for their
 * wrapper clocks, and labels every CAMCC read as a dump, never a vote.
 * CCI timing values are the live DT's qcom,i2c_fast_mode child values
 * (cci-clk-src 0x23c3460; hw-tbuf 0x3e etc.), reproduced in the dump, not
 * reinterpreted.
 */
#if defined(PANDORA)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
/* v100: deferred camera probe needs Mach thread_call (same pattern as fuxi_adreno.c). */
#define MACH_KERNEL_PRIVATE 1
#include <kern/thread_call.h>
#undef MACH_KERNEL_PRIVATE
#include <kern/kern_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/vm_kern.h>
#include <vm/pmap.h>
#include <arm/caches_internal.h>	/* clean_dcache64 for SMMU table publication */
#include "pandora_camera_init_tables.h"	/* AUTO-GEN Android init tables */
#include "pandora_csiphy_lane_regs.h"	/* mainline lane_regs_x1e80100 (3ph D-PHY) */
#include "adreno/ArmSmmu4KStreams.h"	/* SMMUv2 native-4K lease (MIT), as WiFi */

extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, uint32_t);
extern kern_return_t thread_terminate(thread_t);
extern void pandora_apps_smmu_lock(void);
extern void pandora_apps_smmu_unlock(void);
/* vm/pmap.h does not expose pmap_find_phys on this tree (it lives in the
 * machine pmap header); declare it explicitly as pandora_gpu.c does. */
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern void pmap_set_cache_attributes(ppnum_t, unsigned int);
void pandora_camera_init(void);

/* PC_GCC_PA removed: GCC must not be mapped here (see header note). */
#define PC_CAMCC_PA   0x0956d000u
#define PC_BDISTM_PA  0x01760000u
#define PC_TLMM_PA    0x0f100000u
#define PC_GPIO(n)    ((uint32_t)(n) * 0x1000u)
#define PC_CCI_PA(n)  (0x0941b000u + (uint32_t)(n) * 0x1000u)
/* TPG P0 (pandora_tpg=1) block apertures, from the live base.dtb and v24 dtsi
 * (CAMERA_L2_CAMCC_P0 閹?2 / TPG_IMPL 閹?.3). tpg2 pairs with CSID MUX_SEL=3. */
#define PC_TPG2_PA    0x093ff000u
#define PC_CSID0_PA   0x09253000u
/* CSID2 (qcom,csid2@9273000). The live Android HAL binds the wide sensor
 * (nezha_ofilm_ovx10500u_wide_ii) to CSIPHY0 as a 3-lane CPHY device and
 * reports conn_csid_idx=2, so the D-PHY csiphy4/CSID0 pair used by w79..w83
 * is not the path this sensor streams on. */
#define PC_CSID2_PA   0x09273000u
#define PC_VFE0_PA    0x09151000u
#define PC_VFE2_PA    0x09191000u
/* GCC camera AXI bridge page (GCC base 0x100000 + 0x26000). Single sub-page map,
 * never unmapped (pandora_usb/sweet_ufs precedent); hf=0x26014 sf=0x26028, both
 * BRANCH_HALT_SKIP. VFE register access froze without these (direction C); they
 * are the CPU->CAMSS AXI bridge. Android proved both offsets readable at en=0. */
#define PC_GCC_CAM_AXI_PA  0x00126000u
#define PC_GCC_HF_AXI_OFF  0x14u
#define PC_GCC_SF_AXI_OFF  0x28u
/* Camera frame-buffer SMMU = apps-smmu@15000000 (REGFACTS 閹?; the SAME instance
 * WiFi/touch/DPU use, NOT the GPU kgsl-smmu@3da0000). IFE write-master SID
 * 0x1c00 (EXIDS), IOVA window 0x100000..+0xffe00000, both confirmed by live
 * base.dtb and mainline v24. Lease a free bank via the WiFi template. */
#define PC_CAM_SMMU_PA     0x15000000u
#define PC_CAM_SMMU_BYTES  0x00100000u
#define PC_CAM_SID         0x1c00u
#define PC_CAM_IOVA        0x00100000ull
#define PC_CAM_IOVA_LIMIT  0xfff00000ull
#define PC_CAM_FRAME_BYTES 0x01000000u   /* v42: 4096x2304 RAW10 = 11,796,480 B */
#define PC_CAM_TABLE_BYTES 0x00010000u   /* 3-level native-4K pool for one frame */
#define PC_PRIORITY   92               /* as pandora_touch */
#define PC_BIT(n)     (1u << (n))

/* CAMCC GDSC / AHB registers used by C-2b-w1. Offsets and bit meanings come
 * from upstream camcc-kaanapali.c, gdsc.c and clk-branch.c; see
 * CAMERA_C2B_WRITE_SEQUENCE.md 閹?. TITAN_TOP_GDSC sets POLL_CFG_GDSCR, so
 * POWER_UP_COMPLETE is polled in CFG_GDSCR (gdscr + 0x4), not in GDSCR. */
#define PC_GDSCR               0x21334u
#define PC_CFG_GDSCR           0x21338u
#define PC_CORE_AHB_CBCR       0x21348u
#define PC_CAM_TOP_AHB_CBCR    0x2137cu
#define PC_GDSC_SW_COLLAPSE    PC_BIT(0)
#define PC_GDSC_RETAIN_FF      PC_BIT(11)
#define PC_CFG_GDSC_PWR_DOWN   PC_BIT(15)
#define PC_CFG_GDSC_PWR_UP     PC_BIT(16)

/* GDSCR software control/config bits are [23:0]: upstream gdsc.c defines
 * SW_COLLAPSE bit0, HW_CONTROL bit1, SW_OVERRIDE bit2, RETAIN_FF bit11,
 * RETAIN_PERIPH bit13, RETAIN_MEM bit14, and the CLK_DIS/EN_FEW/EN_REST
 * wait fields in bits 15..23. Bit 31 is PWR_ON status and bits 24..30 are
 * hardware status. C-2b-w1 logs show that high byte changing on every access
 * (0x02 -> 0x6a -> 0xfa -> 0x72) while [23:0] stays 0x22f801; a whole-word
 * comparison can therefore never report "restored". */
#define PC_GDSCR_CTRL_MASK     0x00ffffffu
#define PC_CBCR_ENABLE         PC_BIT(0)
#define PC_CBCR_CLK_OFF        PC_BIT(31)

/* CCI0 status registers read (never written) by C-2b-w0. */
#define PC_CCI_HW_VERSION             0x000u
#define PC_CCI_IRQ_MASK_0             0xc04u
#define PC_CCI_IRQ_STATUS_0           0xc0cu
#define PC_CCI_READ_BUF_LEVEL(m)      (0x11cu + 0x100u * (m))
/* Upstream i2c-qcom-cci.c CCI_I2C_Mm_* offsets, used read-only by w3. */
#define PC_CCI_SCL_CTL(m)             (0x100u + 0x100u * (m))
#define PC_CCI_SDA_CTL_0(m)           (0x104u + 0x100u * (m))
/* Queue word counters, needed by w0/w1/w3 status dumps. */
#define PC_CCI_Qn_EXEC_WORD_CNT(m, q) (0x300u + 0x200u * (m) + 0x100u * (q))
#define PC_CCI_I2C_Mm_Qn_CUR_CMD(m, q) (0x308u + 0x200u * (m) + 0x100u * (q))
#define PC_CCI_Qn_CUR_WORD_CNT(m, q)  (0x304u + 0x200u * (m) + 0x100u * (q))
#define PC_CCI_Qn_CUR_CMD(m, q)       (0x308u + 0x200u * (m) + 0x100u * (q))
#define PC_CCI_Qn_REPORT_STATUS(m, q) (0x30cu + 0x200u * (m) + 0x100u * (q))
#define PC_CCI_Qn_LOAD_DATA(m, q)     (0x310u + 0x200u * (m) + 0x100u * (q))

/* C-2b-w2. camcc-kaanapali.c: cam_cc_cci_0_clk has halt_reg/enable_reg
 * 0x21268, BRANCH_HALT, enable_mask BIT(0). Its parent
 * cam_cc_cci_0_clk_src has cmd_rcgr 0x21250 with cfg_off = 0 (clk-rcg2.c
 * RCG_CFG_OFFSET), so CFG/M/N/D are +4/+8/+0xc/+0x10. CMD_RCGR bit31 is
 * CMD_ROOT_OFF; C-2b-p already read 0x80000000 (root off). The RCG's only
 * frequency entry is CAM_CC_PLL0_OUT_EVEN / 16 = 37.5 MHz, and PLL0 is a
 * TAYCAN_EKO_T alpha PLL needing its own config + lock sequence. w2 therefore
 * only READS these offsets and writes the single CCI0 branch CBCR; it never
 * writes a RCG, a PLL, a rail, a GPIO or a CCI queue word. */
#define PC_CCI0_CBCR               0x21268u
#define PC_CCI0_CMD_RCGR           0x21250u
#define PC_CCI0_CFG_RCGR           0x21254u
#define PC_CCI0_M_REG              0x21258u
#define PC_CCI0_N_REG              0x2125cu
#define PC_CCI0_D_REG              0x21260u
#define PC_CMD_ROOT_OFF            PC_BIT(31)

/* TAYCAN_ELU PLL0 register offsets from the CAMCC base (cam_cc_pll0.offset=0x0).
 * These come from clk_alpha_pll_regs[CLK_ALPHA_PLL_TYPE_TAYCAN_EKO_T] (=ELU):
 * MODE+0x0 OPMCDE+0x4 STATE+0x8 STATUS+0xc L+0x10 ALPHA+0x14 USER_CTL+0x18
 * USER_CTL_U+0x1c CONFIG_CTL+0x20 CONFIG_CTL_U+0x24 CONFIG_CTL_U1+0x28
 * TEST_CTL+0x2c TEST_CTL_U+0x30. Used read-only by the w4 snapshot. */
#define PC_PLL0_MODE              0x000u
#define PC_PLL0_OPMCDE            0x004u
#define PC_PLL0_STATE             0x008u
#define PC_PLL0_STATUS            0x00cu
#define PC_PLL0_L_VAL             0x010u
#define PC_PLL0_ALPHA             0x014u
#define PC_PLL0_USER_CTL          0x018u
#define PC_PLL0_USER_CTL_U        0x01cu
#define PC_PLL0_CONFIG_CTL        0x020u
#define PC_PLL0_CONFIG_CTL_U      0x024u
#define PC_PLL0_CONFIG_CTL_U1     0x028u
#define PC_PLL0_TEST_CTL          0x02cu
#define PC_PLL0_TEST_CTL_U        0x030u

/* C-2b-w5: CCI0 RCG source-switch bit layout, from cached clk-rcg2.c
 * (lines 27-43). CFG_RCGR = camcc+0x21254, CMD_RCGR = camcc+0x21250.
 *   CFG_SRC_SEL    [10:8]  (parent_map index; 2 = P_CAM_CC_PLL0_OUT_EVEN)
 *   CFG_SRC_DIV    [7:0]    (pre_div; hid_width=5 -> mask 0x1f; freq_tbl div=16)
 *   CFG_MODE       [13:12]  (0 = single-edge / integer)
 *   CFG_HW_CLK_CTRL [20]    (already set in the running register)
 *   CMD_UPDATE     [0]      (write 1, poll until the hardware clears it)
 * cam_cc_cci_0_clk_src: parent_map_1 index 2 = P_CAM_CC_PLL0_OUT_EVEN;
 * freq_tbl F(37500000, PLL0_OUT_EVEN, 16, 0, 0) -> 600 MHz / 16 = 37.5 MHz.
 * Force-enable = enabling the CCI0 branch CBCR: HW_CLK_CTRL un-parks the root
 * (CMD_ROOT_OFF clears), exactly as w2/w3 observed -- no separate PLL or
 * CMD_ROOT_EN write. See CAMERA_C2BW4_RESULT.md and cached clk-rcg2.c
 * update_config() (CMD_UPDATE + poll CMD_UPDATE clear). */
#define PC_CFG_SRC_SEL_MASK    0x00000700u
#define PC_CFG_SRC_SEL_SHIFT   8u
#define PC_CFG_SRC_DIV_MASK    0x0000001fu
#define PC_CFG_MODE_MASK       0x00003000u
#define PC_CFG_HW_CLK_CTRL     0x00100000u
#define PC_CMD_UPDATE          0x00000001u
#define PC_CMD_ROOT_EN         0x00000002u


/* Bounded polls: pc_sleep() is millisecond-granular, so 20 x 1 ms is a
 * deliberately generous bound (upstream uses 2 ms for GDSC and 200 us for a
 * branch). A generous timeout cannot manufacture a success: the status bit
 * still has to be observed. */
#define PC_POLL_STEPS          20u

static vm_offset_t pc_camcc, pc_bdistm, pc_tlmm;
static vm_offset_t pc_cci[3];
static int pc_chan;
static unsigned pc_level;
static unsigned pc_tpg;
static unsigned pc_csiphy;
static vm_offset_t pc_csiphy0_va;	/* CSIPHY0 aperture kept for slice-B diagnostics */
static unsigned pc_steps_ms;
static bool pc_started;

static uint32_t
pc_rd(vm_offset_t b, uint32_t o)
{
	uint32_t v = *(volatile uint32_t *)(b + o);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

/* First write helper in this file. C-2b-w1 uses it on exactly three CAMCC
 * registers. The trailing read forces the write out before the caller polls a
 * status bit; no aperture is ever unmapped. */
static void
pc_wr(vm_offset_t b, uint32_t o, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(b + o) = v;
	__asm__ volatile("dmb oshld" ::: "memory");
	(void)pc_rd(b, o);
}

static void
pc_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&pc_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
pc_step(const char *what, uint32_t pa)
{
	if (pc_steps_ms) {
		printf("PANDORA CAMERA: next: first access to %s at %#x\n", what, pa);
		pc_sleep(pc_steps_ms);
	}
}

/* Print one CCI controller's header registers (read-only). CCI register
 * offsets are not asserted from a spec in this file: the dump prints raw
 * values at the offsets the other QCOM drivers use, prefixed as raw, so a
 * later agent can cross-check against camss-cci without this file having
 * chosen a wrong offset. */
static void
pc_cci_dump(unsigned n)
{
	vm_offset_t c = pc_cci[n];
	printf("PANDORA CAMERA: CCI%u @ %#x: 0x000=%#x 0x004=%#x 0x008=%#x 0x00c=%#x "
	    "0x010=%#x 0x014=%#x 0x018=%#x 0x01c=%#x 0x020=%#x 0x040=%#x 0x080=%#x 0x0c0=%#x\n",
	    n, PC_CCI_PA(n),
	    pc_rd(c, 0x000), pc_rd(c, 0x004), pc_rd(c, 0x008), pc_rd(c, 0x00c),
	    pc_rd(c, 0x010), pc_rd(c, 0x014), pc_rd(c, 0x018), pc_rd(c, 0x01c),
	    pc_rd(c, 0x020), pc_rd(c, 0x040), pc_rd(c, 0x080), pc_rd(c, 0x0c0));
	/* Per-master timing (upstream camss-cci.c: SCL_CTL/SDA_CTL_0/1/2/MISC_CTL
	 * at 0x100 + 0x100*master; each packs two DT fast-mode fields, see the
	 * header note). Clocked hardware returns the DT values
	 * (thigh 0x26, tlow 0x38, tsu_sto 0x28, tsu_sta 0x28, tbuf 0x3e, thd_dat
	 * 0x16, thd_sta 0x23, trdhld 6, tsp 3, stretch 0); unclocked reads 0. */
	for (unsigned m = 0; m < 2; m++) {
		uint32_t b = 0x100u + 0x100u * m;
		printf("PANDORA CAMERA: CCI%u master%u SCL=%#x SDA01=%#x SDA2=%#x MISC=%#x\n",
		    n, m, pc_rd(c, b), pc_rd(c, b + 4), pc_rd(c, b + 8), pc_rd(c, b + 12));
	}
}

static void
pc_camcc_dump(void)
{
	/* Read-only clock state. Offsets below are GCC/CAMCC CBCR-style state
	 * registers used by the other pandora drivers (CLK_OFF = bit 31).
	 * No vote is cast here: this file must not change clock state. */
	printf("PANDORA CAMCC @ %#x: 0x000=%#x 0x004=%#x 0x008=%#x 0x00c=%#x 0x010=%#x 0x014=%#x\n",
	    PC_CAMCC_PA,
	    pc_rd(pc_camcc, 0x000), pc_rd(pc_camcc, 0x004), pc_rd(pc_camcc, 0x008),
	    pc_rd(pc_camcc, 0x00c), pc_rd(pc_camcc, 0x010), pc_rd(pc_camcc, 0x014));
	printf("PANDORA BDISTM @ %#x: 0x000=%#x 0x004=%#x 0x008=%#x 0x00c=%#x\n",
	    PC_BDISTM_PA,
	    pc_rd(pc_bdistm, 0x000), pc_rd(pc_bdistm, 0x004),
	    pc_rd(pc_bdistm, 0x008), pc_rd(pc_bdistm, 0x00c));
}

/* C-2b-p upstream clock-offset probe.
 *
 * One register per pair of printfs on purpose: an MMIO read into an aperture
 * that is powered off raises a Synchronous External abort (the failure mode
 * that killed sweet_usb_probe() when it read the stale Sweet GCC offset). The
 * offset and name are emitted before the read, so the persistent log keeps the
 * last attempted address even if the read never returns. It runs after every
 * C-2a line, which keeps the already verified C-2a evidence intact.
 *
 * Offsets come from drivers/clk/qcom/camcc-kaanapali.c and
 * cambistmclkcc-kaanapali.c; CAMERA_C2B_CLOCK_INPUTS.md records the DT clock
 * ID, rate and /proc/iomem cross-check. They remain candidates until this
 * probe succeeds here. No register is written and no clock is voted. */
static void
pc_clock_probe(void)
{
	static const struct pc_reg {
		uint32_t off;
		const char *name;
	} camcc_regs[] = {
		{ 0x21250, "cci0_src_cmd_rcgr" },
		{ 0x21268, "cci0_cbcr" },
		{ 0x2126c, "cci1_src_cmd_rcgr" },
		{ 0x21284, "cci1_cbcr" },
		{ 0x21288, "cci2_src_cmd_rcgr" },
		{ 0x212a0, "cci2_cbcr" },
		{ 0x21334, "titan_top_gdscr" },
		{ 0x21348, "core_ahb_cbcr" },
		{ 0x21364, "gdsc_clk_cbcr" },
		{ 0x21368, "sleep_clk_cbcr" },
		{ 0x2137c, "cam_top_ahb_cbcr" },
		{ 0x21390, "drv_xo_cbcr" },
		{ 0x21398, "drv_ahb_cbcr" },
	}, bdistm_regs[] = {
		{ 0x4000, "mclk0_src_cmd_rcgr" },
		{ 0x4018, "mclk0_cbcr" },
		{ 0x4038, "mclk2_src_cmd_rcgr" },
		{ 0x4050, "mclk2_cbcr" },
		{ 0x4054, "mclk3_src_cmd_rcgr" },
		{ 0x406c, "mclk3_cbcr" },
		{ 0x4070, "mclk4_src_cmd_rcgr" },
		{ 0x4088, "mclk4_cbcr" },
		{ 0x40e0, "sleep_clk_cbcr" },
	};

	printf("PANDORA CAMERA: C-2b-p upstream clock probe (read-only, no vote)\n");
	pc_step("CAMCC upstream clock offsets", PC_CAMCC_PA + 0x21250u);
	for (unsigned i = 0; i < sizeof(camcc_regs) / sizeof(camcc_regs[0]); i++) {
		printf("PANDORA CAMERA: CAMCC +%#x %s = ", camcc_regs[i].off, camcc_regs[i].name);
		printf("%#x\n", pc_rd(pc_camcc, camcc_regs[i].off));
	}
	pc_step("BDISTM upstream clock offsets", PC_BDISTM_PA + 0x4000u);
	for (unsigned i = 0; i < sizeof(bdistm_regs) / sizeof(bdistm_regs[0]); i++) {
		printf("PANDORA CAMERA: BDISTM +%#x %s = ", bdistm_regs[i].off, bdistm_regs[i].name);
		printf("%#x\n", pc_rd(pc_bdistm, bdistm_regs[i].off));
	}
	printf("PANDORA CAMERA: C-2b-p clock probe done (read-only)\n");
}

/* Emit the register name and offset BEFORE the read, one register per line,
 * so a Synchronous External abort still leaves the last attempted offset in
 * the persistent log. Used by both read-only snapshots (w0 before the write,
 * w1 while the domain is up). No write is issued here. */
static void
pc_dump_reg(const char *phase, const char *what, vm_offset_t b, uint32_t off)
{
	printf("PANDORA CAMERA: %s %s +%#x = ", phase, what, off);
	printf("%#x\n", pc_rd(b, off));
}

static void
pc_w0_dump(void)
{
	printf("PANDORA CAMERA: C-2b-w0 status snapshot (read-only, before any write)\n");
	pc_dump_reg("w0", "CAMCC cfg_gdscr", pc_camcc, PC_CFG_GDSCR);
	if (!pc_cci[0]) {
		printf("PANDORA CAMERA: C-2b-w0 CCI0 unmapped, CCI status skipped\n");
	} else {
		pc_dump_reg("w0", "CCI0 hw_version", pc_cci[0], PC_CCI_HW_VERSION);
		pc_dump_reg("w0", "CCI0 irq_mask_0", pc_cci[0], PC_CCI_IRQ_MASK_0);
		pc_dump_reg("w0", "CCI0 irq_status_0", pc_cci[0], PC_CCI_IRQ_STATUS_0);
		pc_dump_reg("w0", "CCI0 m0q0 cur_word_cnt", pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(0, 0));
		pc_dump_reg("w0", "CCI0 m0q1 cur_word_cnt", pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(0, 1));
		pc_dump_reg("w0", "CCI0 m0 read_buf_level", pc_cci[0], PC_CCI_READ_BUF_LEVEL(0));
		pc_dump_reg("w0", "CCI0 m0 scl_ctl", pc_cci[0], 0x100u);
	}
	printf("PANDORA CAMERA: C-2b-w0 snapshot done (read-only)\n");
}

/* C-2b-w1: re-read CCI0 status while its parent GDSC is up but the CCI branch
 * and RCG are still off. w0's zeros came from an unpowered domain; this tells
 * the next stage whether the controller becomes readable with the domain alone
 * or needs its own branch clock too. Read-only. */
static void
pc_w1_cci_snapshot(void)
{
	if (!pc_cci[0]) {
		printf("PANDORA CAMERA: w1 CCI0 after-domain snapshot skipped (unmapped)\n");
		return;
	}
	printf("PANDORA CAMERA: w1 CCI0 after-domain status (read-only; CCI branch/RCG still off)\n");
	pc_dump_reg("w1", "CCI0 hw_version", pc_cci[0], PC_CCI_HW_VERSION);
	pc_dump_reg("w1", "CCI0 irq_mask_0", pc_cci[0], PC_CCI_IRQ_MASK_0);
	pc_dump_reg("w1", "CCI0 irq_status_0", pc_cci[0], PC_CCI_IRQ_STATUS_0);
	pc_dump_reg("w1", "CCI0 m0q0 cur_word_cnt", pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(0, 0));
	pc_dump_reg("w1", "CCI0 m0 scl_ctl", pc_cci[0], 0x100u);
	printf("PANDORA CAMERA: w1 CCI0 after-domain snapshot done (read-only)\n");
}

static int
pc_wait_gdsc_up(void)
{
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		uint32_t cfg = pc_rd(pc_camcc, PC_CFG_GDSCR);
		printf("PANDORA CAMERA: w1 gdsc poll %u cfg_gdscr=%#x\n", i, cfg);
		if (cfg & PC_CFG_GDSC_PWR_UP) {
			return 0;
		}
		pc_sleep(1);
	}
	return ETIMEDOUT;
}

/* Upstream gdsc_disable() -> gdsc_toggle_logic() -> gdsc_poll_status() polls
 * CFG_GDSCR POWER_DOWN_COMPLETE (bit 15) for a POLL_CFG_GDSCR domain. One
 * read is not proof the domain returned to OFF. */
static int
pc_wait_gdsc_down(void)
{
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		uint32_t cfg = pc_rd(pc_camcc, PC_CFG_GDSCR);
		printf("PANDORA CAMERA: w1 gdsc-down poll %u cfg_gdscr=%#x\n", i, cfg);
		if (cfg & PC_CFG_GDSC_PWR_DOWN) {
			return 0;
		}
		pc_sleep(1);
	}
	return ETIMEDOUT;
}

static int
pc_wait_branch_on(const char *phase, uint32_t off)
{
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		uint32_t v = pc_rd(pc_camcc, off);
		printf("PANDORA CAMERA: %s branch +%#x poll %u cbcr=%#x\n", phase, off, i, v);
		if (!(v & PC_CBCR_CLK_OFF)) {
			return 0;
		}
		pc_sleep(1);
	}
	return ETIMEDOUT;
}

/* C-2b-w2, part 1: read-only. Expose the CCI0 RCG state while the parent GDSC
 * is up. C-2b-p read CMD_RCGR = 0x80000000 with the domain off; this says
 * whether the root is still parked and is the input for a later PLL/RCG
 * bring-up. No RCG, PLL or CBCR is written here. */
static void
pc_w2_dump(void)
{
	printf("PANDORA CAMERA: C-2b-w2 RCG snapshot (read-only; no RCG/PLL write)\n");
	pc_dump_reg("w2", "CCI0 cmd_rcgr", pc_camcc, PC_CCI0_CMD_RCGR);
	pc_dump_reg("w2", "CCI0 cfg_rcgr", pc_camcc, PC_CCI0_CFG_RCGR);
	pc_dump_reg("w2", "CCI0 m", pc_camcc, PC_CCI0_M_REG);
	pc_dump_reg("w2", "CCI0 n", pc_camcc, PC_CCI0_N_REG);
	pc_dump_reg("w2", "CCI0 d", pc_camcc, PC_CCI0_D_REG);
	pc_dump_reg("w2", "CCI0 cbcr", pc_camcc, PC_CCI0_CBCR);
	printf("PANDORA CAMERA: w2 cmd_root_off=%s\n",
	    (pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) & PC_CMD_ROOT_OFF) ? "yes" : "no");
}

/* C-2b-w3: read-only controller status while the CCI0 branch is on. This
 * answers whether the CCI block itself becomes live (timing / queue / IRQ)
 * once the branch runs, or whether those registers still need explicit setup.
 * No queue word, IRQ mask or timing register is written. */
static void
pc_w3_controller(const char *phase)
{
	if (!pc_cci[0]) {
		printf("PANDORA CAMERA: %s CCI0 controller snapshot skipped (unmapped)\n", phase);
		return;
	}
	printf("PANDORA CAMERA: %s CCI0 controller status (read-only)\n", phase);
	pc_dump_reg(phase, "CCI0 hw_version", pc_cci[0], PC_CCI_HW_VERSION);
	pc_dump_reg(phase, "CCI0 irq_mask_0", pc_cci[0], PC_CCI_IRQ_MASK_0);
	pc_dump_reg(phase, "CCI0 irq_status_0", pc_cci[0], PC_CCI_IRQ_STATUS_0);
	pc_dump_reg(phase, "CCI0 m0q0 cur_word_cnt", pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(0, 0));
	pc_dump_reg(phase, "CCI0 m0 read_buf_level", pc_cci[0], PC_CCI_READ_BUF_LEVEL(0));
	pc_dump_reg(phase, "CCI0 m0 scl_ctl", pc_cci[0], PC_CCI_SCL_CTL(0));
	pc_dump_reg(phase, "CCI0 m0 sda_ctl_0", pc_cci[0], PC_CCI_SDA_CTL_0(0));
}

/* C-2b-w4: read-only TAYCAN_ELU PLL0 + CCI0 RCG state snapshot. This is the
 * device-side read of PLL0's runtime state that 閹? of
 * CAMERA_C2B_RCG_CCI_INPUTS.md lists as still open. The authoritative
 * clk_taycan_elu_pll_configure() body is NOT in torvalds/linux (only the enum
 * /regs table / dispatch case are), and the PLL bit masks live in clk-regmap.h
 * which is not cached, so this probe does NOT write any PLL register 闁?it only
 * reads and prints the raw values alongside the known config values for
 * comparison. Decoding the MODE/STATE/STATUS bits is best-effort until those
 * masks are located; the raw hex is the deliverable. No clock is voted. */
static void
pc_w4_pll_snapshot(void)
{
	uint32_t mode, opmcde, state, status, lval, alpha, uctl, uctu;
	uint32_t cfg, cfgu, cfgu1, tctl, tctu;

	if (!pc_camcc) {
		printf("PANDORA CAMERA: w4 PLL0 snapshot skipped (camcc unmapped)\n");
		return;
	}
	mode   = pc_rd(pc_camcc, PC_PLL0_MODE);
	opmcde = pc_rd(pc_camcc, PC_PLL0_OPMCDE);
	state  = pc_rd(pc_camcc, PC_PLL0_STATE);
	status = pc_rd(pc_camcc, PC_PLL0_STATUS);
	lval   = pc_rd(pc_camcc, PC_PLL0_L_VAL);
	alpha  = pc_rd(pc_camcc, PC_PLL0_ALPHA);
	uctl   = pc_rd(pc_camcc, PC_PLL0_USER_CTL);
	uctu   = pc_rd(pc_camcc, PC_PLL0_USER_CTL_U);
	cfg    = pc_rd(pc_camcc, PC_PLL0_CONFIG_CTL);
	cfgu   = pc_rd(pc_camcc, PC_PLL0_CONFIG_CTL_U);
	cfgu1  = pc_rd(pc_camcc, PC_PLL0_CONFIG_CTL_U1);
	tctl   = pc_rd(pc_camcc, PC_PLL0_TEST_CTL);
	tctu   = pc_rd(pc_camcc, PC_PLL0_TEST_CTL_U);
	printf("PANDORA CAMERA: C-2b-w4 PLL0 (TAYCAN_ELU, camcc+0x0) read-only snapshot\n");
	printf("PANDORA CAMERA: w4 PLL0 mode     +0x000=%#x  opmcde +0x004=%#x  state +0x008=%#x  status +0x00c=%#x\n",
	    mode, opmcde, state, status);
	printf("PANDORA CAMERA: w4 PLL0 l_val    +0x010=%#x (config l=%#x)  alpha +0x014=%#x (config alpha=%#x)\n",
	    lval, 0x3eu, alpha, 0x8000u);
	printf("PANDORA CAMERA: w4 PLL0 user_ctl +0x018=%#x (config %#x)  user_ctu +0x01c=%#x (config %#x)\n",
	    uctl, 0x00008408u, uctu, 0x00000002u);
	printf("PANDORA CAMERA: w4 PLL0 cfg_ctl  +0x020=%#x (config %#x)  cfg_ctu +0x024=%#x (config %#x)  cfg_ctu1 +0x028=%#x (config %#x)\n",
	    cfg, 0x25c400e7u, cfgu, 0x0a8062e0u, cfgu1, 0xf51dea20u);
	printf("PANDORA CAMERA: w4 PLL0 test_ctl +0x02c=%#x  test_ctu +0x030=%#x\n", tctl, tctu);
	printf("PANDORA CAMERA: w4 CCI0 cmd_rcgr +0x21250=%#x cfg_rcgr +0x21254=%#x m +0x21258=%#x n +0x2125c=%#x d +0x21260=%#x cbcr +0x21268=%#x\n",
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR), pc_rd(pc_camcc, PC_CCI0_CFG_RCGR),
	    pc_rd(pc_camcc, PC_CCI0_M_REG), pc_rd(pc_camcc, PC_CCI0_N_REG),
	    pc_rd(pc_camcc, PC_CCI0_D_REG), pc_rd(pc_camcc, PC_CCI0_CBCR));
}

/* C-2b-w2/w3: write ONLY the CCI0 branch CBCR BIT(0) and bounded-poll
 * CLK_OFF. Capture the full CMD_RCGR / CFG_RCGR before and after so the
 * hardware's ROOT_OFF behaviour is visible, and read the controller state
 * while the branch is on. The caller restores the exact pre-write CBCR and
 * checks that the RCG root re-parked. Returns true only if CLK_OFF cleared. */
static bool
pc_w2_branch(uint32_t *before, uint32_t *cmd_before, uint32_t *cfg_before)
{
	uint32_t v = pc_rd(pc_camcc, PC_CCI0_CBCR);
	uint32_t cmd_after, cfg_after;
	int ret;

	*before = v;
	*cmd_before = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	*cfg_before = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);
	printf("PANDORA CAMERA: C-2b-w2 CCI0 branch before=%#x cmd_rcgr=%#x cfg_rcgr=%#x "
	    "(BIT(0) only; RCG/PLL untouched)\n", v, *cmd_before, *cfg_before);
	pc_step("w2 CCI0 branch", PC_CAMCC_PA + PC_CCI0_CBCR);
	pc_wr(pc_camcc, PC_CCI0_CBCR, v | PC_CBCR_ENABLE);
	ret = pc_wait_branch_on("w2", PC_CCI0_CBCR);
	cmd_after = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	cfg_after = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);
	printf("PANDORA CAMERA: C-2b-w2 CCI0 branch after=%#x poll_ret=%d cmd_rcgr=%#x "
	    "cfg_rcgr=%#x root_off=%s\n",
	    pc_rd(pc_camcc, PC_CCI0_CBCR), ret, cmd_after, cfg_after,
	    (cmd_after & PC_CMD_ROOT_OFF) ? "yes" : "no");
	pc_w3_controller("w3-branch-on");
	return ret == 0;
}

/* C-2b-w5: switch the CCI0 RCG source from XO (SRC_SEL=0) to
 * PLL0_OUT_EVEN/16 (37.5 MHz) using the cached clk_rcg2_shared_set_rate
 * handshake, then roll it back. Runs while the parent TITAN_TOP GDSC and the
 * AHB branches are already up (called from pc_w1_bringup after w2).
 *
 * Sequence (cached clk-rcg2.c update_config / clk_rcg2_configure):
 *   1. snapshot CMD_RCGR/CFG_RCGR/CBCR before.
 *   2. force-enable root + branch on: write CCI0 CBCR BIT(0), poll CLK_OFF
 *      clear. HW_CLK_CTRL un-parks the root (CMD_ROOT_OFF clears) -- proven in
 *      w2/w3, so this IS the force-enable; no separate CMD_ROOT_EN write.
 *   3. write CFG_RCGR with SRC_SEL=2 (PLL0_OUT_EVEN), SRC_DIV=16, keep
 *      HW_CLK_CTRL, MODE=0.
 *   4. commit: write CMD_RCGR CMD_UPDATE, poll CMD_UPDATE until it clears.
 *   5. read back CFG_RCGR/CMD_RCGR/CBCR; report whether SRC_SEL switched.
 *   6. roll back in reverse: restore CFG, CMD_UPDATE+poll, then branch off
 *      (root re-parks, as w3 proved), verify CMD_RCGR+CFG_RCGR restored.
 * No PLL register, RCG M/N, rail, GPIO or CCI queue word is touched. Every
 * failure is printed and still rolls back; a missing status bit is never
 * turned into success. */
static void __unused
pc_w5_rcg_switch(void)
{
	uint32_t cbcr_before, cmd_before, cfg_before;
	uint32_t cfg_new, cmd_after, cfg_after, cbcr_after;
	uint32_t cmd_restored, cfg_restored;
	int upd_ret = 0, rb_upd_ret = 0;
	bool switched = false, root_reparked = false, restored_clean = false;

	if (!pc_camcc) {
		printf("PANDORA CAMERA: C-2b-w5 skipped (camcc unmapped)\n");
		return;
	}
	cbcr_before = pc_rd(pc_camcc, PC_CCI0_CBCR);
	cmd_before  = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	cfg_before  = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);
	printf("PANDORA CAMERA: C-2b-w5 RCG switch before: cbcr=%#x cmd_rcgr=%#x "
	    "cfg_rcgr=%#x root_off=%s src_sel=%u src_div=%u hw_clk_ctrl=%s\n",
	    cbcr_before, cmd_before, cfg_before,
	    (cmd_before & PC_CMD_ROOT_OFF) ? "yes" : "no",
	    (unsigned)((cfg_before & PC_CFG_SRC_SEL_MASK) >> PC_CFG_SRC_SEL_SHIFT),
	    (unsigned)(cfg_before & PC_CFG_SRC_DIV_MASK),
	    (cfg_before & PC_CFG_HW_CLK_CTRL) ? "yes" : "no");

	/* 2. branch on (running clock to observe), then FORCE-ENABLE root via
	 *    CMD_ROOT_EN. HW_CLK_CTRL branch-on alone un-parks the root (clock
	 *    runs) but does NOT make CMD_UPDATE latch -- the RCG needs CMD_ROOT_EN
	 *    set, exactly like Linux clk_rcg2_shared_set_rate's clk_rcg2_set_force_enable.
	 *    Without it CMD_UPDATE times out and the new source is never applied. */
	pc_step("w5 CCI0 branch", PC_CAMCC_PA + PC_CCI0_CBCR);
	pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before | PC_CBCR_ENABLE);
	if (pc_wait_branch_on("w5", PC_CCI0_CBCR) != 0) {
		printf("PANDORA CAMERA: C-2b-w5 branch did NOT come up; aborting "
		    "switch (no CFG write issued)\n");
		pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before);
		return;
	}
	pc_step("w5 force-enable root", PC_CAMCC_PA + PC_CCI0_CMD_RCGR);
	pc_wr(pc_camcc, PC_CCI0_CMD_RCGR,
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) | PC_CMD_ROOT_EN);
	bool root_on = false;
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (!(pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) & PC_CMD_ROOT_OFF)) {
			root_on = true;
			break;
		}
		pc_sleep(1);
	}
	printf("PANDORA CAMERA: C-2b-w5 root force-enabled=%s cmd_rcgr=%#x\n",
	    root_on ? "yes" : "NO", pc_rd(pc_camcc, PC_CCI0_CMD_RCGR));

	/* 3. compute new CFG_RCGR: SRC_SEL=2, SRC_DIV=16, keep HW_CLK_CTRL, MODE=0. */
	cfg_new = (cfg_before &
	    ~(PC_CFG_SRC_SEL_MASK | PC_CFG_SRC_DIV_MASK | PC_CFG_MODE_MASK |
	      PC_CFG_HW_CLK_CTRL)) |
	    (2u << PC_CFG_SRC_SEL_SHIFT) | (16u << 0) | PC_CFG_HW_CLK_CTRL;
	printf("PANDORA CAMERA: C-2b-w5 writing cfg_rcgr=%#x (SRC_SEL=2 PLL0_OUT_EVEN, "
	    "SRC_DIV=16, HW_CLK_CTRL kept, MODE=0)\n", cfg_new);
	pc_step("w5 CFG_RCGR", PC_CAMCC_PA + PC_CCI0_CFG_RCGR);
	pc_wr(pc_camcc, PC_CCI0_CFG_RCGR, cfg_new);

	/* 4. commit: CMD_UPDATE + poll CMD_UPDATE clear (update_config). */
	pc_wr(pc_camcc, PC_CCI0_CMD_RCGR,
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) | PC_CMD_UPDATE);
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (!(pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) & PC_CMD_UPDATE)) {
			upd_ret = 0;
			break;
		}
		pc_sleep(1);
		upd_ret = ETIMEDOUT;
	}
	printf("PANDORA CAMERA: C-2b-w5 update_config ret=%d\n", upd_ret);

	/* 5. read back after. SWITCHED requires BOTH the new SRC_SEL in CFG_RCGR AND
	 *    the hardware having ACKed CMD_UPDATE (cmd_update_clear). A register write
	 *    alone is NOT proof -- if CMD_UPDATE is still set the RCG never latched
	 *    the new source. */
	cmd_after  = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	cfg_after  = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);
	cbcr_after = pc_rd(pc_camcc, PC_CCI0_CBCR);
	bool update_acked = !(cmd_after & PC_CMD_UPDATE);
	switched = (((cfg_after & PC_CFG_SRC_SEL_MASK) >> PC_CFG_SRC_SEL_SHIFT) == 2u)
	    && update_acked;
	printf("PANDORA CAMERA: C-2b-w5 after: cbcr=%#x cmd_rcgr=%#x cfg_rcgr=%#x "
	    "src_sel=%u src_div=%u clk_off=%s update_acked=%s -> %s\n",
	    cbcr_after, cmd_after, cfg_after,
	    (unsigned)((cfg_after & PC_CFG_SRC_SEL_MASK) >> PC_CFG_SRC_SEL_SHIFT),
	    (unsigned)(cfg_after & PC_CFG_SRC_DIV_MASK),
	    (cbcr_after & PC_CBCR_CLK_OFF) ? "yes" : "no",
	    update_acked ? "yes" : "no",
	    switched ? "SWITCHED" : "NOT SWITCHED");
	pc_w3_controller("w5-switched");

	/* 6. roll back in reverse: restore CFG, CMD_UPDATE+poll, CLEAR force-enable,
	 *    branch off -> HW_CLK_CTRL re-parks the root. */
	pc_step("w5 rollback", PC_CAMCC_PA + PC_CCI0_CFG_RCGR);
	pc_wr(pc_camcc, PC_CCI0_CFG_RCGR, cfg_before);
	pc_wr(pc_camcc, PC_CCI0_CMD_RCGR,
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) | PC_CMD_UPDATE);
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (!(pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) & PC_CMD_UPDATE)) {
			rb_upd_ret = 0;
			break;
		}
		pc_sleep(1);
		rb_upd_ret = ETIMEDOUT;
	}
	/* clear force-enable (CMD_ROOT_EN), then branch off. Without clearing
	 * CMD_ROOT_EN the root would stay force-enabled after the probe. */
	pc_wr(pc_camcc, PC_CCI0_CMD_RCGR,
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) & ~PC_CMD_ROOT_EN);
	pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before);
	cmd_restored = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	cfg_restored = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);
	root_reparked = (cmd_restored & PC_CMD_ROOT_OFF) != 0;
	restored_clean = (cmd_restored == cmd_before) &&
	    (cfg_restored == cfg_before);
	printf("PANDORA CAMERA: C-2b-w5 cleanup: cmd_rcgr=%#x (before=%#x) "
	    "cfg_rcgr=%#x (before=%#x) root_reparked=%s rb_update=%d -> %s\n",
	    cmd_restored, cmd_before, cfg_restored, cfg_before,
	    root_reparked ? "yes" : "no", rb_upd_ret,
	    restored_clean ? "CLEAN" : "LEFTOVER (probe changed CCI0 RCG state)");
	if (switched) {
		printf("PANDORA CAMERA: C-2b-w5 result: branch_up=yes source_switched=yes "
		    "rollback=%s -> %s\n", restored_clean ? "CLEAN" : "LEFTOVER",
		    restored_clean ? "PASS (runtime proof PLL0 usable w/o sw enable)"
		                   : "PARTIAL (switch ok, rollback incomplete)");
	} else {
		printf("PANDORA CAMERA: C-2b-w5 result: source NOT switched; "
		    "update_acked=%s rollback=%s\n",
		    update_acked ? "yes" : "no", restored_clean ? "CLEAN" : "LEFTOVER");
	}
}

/* C-2b-w6: diagnose the CMD_UPDATE non-ack seen in w5 (update_config ret=60,
 * ETIMEDOUT). Four hypotheses, one boot, CCI0 RCG registers only -- no PLL,
 * no RCG M/N/D, no rail/GPIO/CCI transaction:
 *
 *   Phase A: reproduce w5 exactly (branch-on + CMD_ROOT_EN force-enable +
 *            write CFG_RCGR SRC_SEL=2/SRC_DIV=16/HW_CLK_CTRL + CMD_UPDATE).
 *   Phase B (H2): if CMD_UPDATE is stuck, write 0 explicitly to clear it.
 *            Does the bit clear, or is it frozen hardware state?
 *   Phase C (H5): CMD_UPDATE again with CFG_HW_CLK_CTRL cleared. Is the
 *            update refused *because* bit 20 is set?
 *   Phase D (H1/H4): restore HW_CLK_CTRL CFG, then branch off->on. Does the
 *            mux reload without CMD_UPDATE? Then retry CMD_UPDATE once more
 *            (maybe the reload unblocks it).
 *   Phase E (H3): read-only PLL0 dump (USER_CTL/USER_CTL_U/STATE/STATUS) --
 *            is PLL0_OUT_EVEN output gated even though the PLL is running?
 *   Phase F: rollback. Restore CFG, CMD_UPDATE + poll, explicit 0-clear if
 *            frozen, clear CMD_ROOT_EN, branch off -> HW_CLK_CTRL re-parks
 *            the root. CLEAN = ROOT_OFF set + CMD_UPDATE/CMD_ROOT_EN clear +
 *            CFG restored (this is the state w3 checks as 0x80000000).
 */
static void __unused
pc_w6_update_diag(void)
{
	uint32_t cbcr_before, cmd_before, cfg_before;
	uint32_t cfg_new, v;
	bool update_acked = false;
	bool h2_clear_worked = false;
	bool h5_acked = false;
	bool h1_clock_ran = false;
	bool h1d2_acked = false;
	int upd_ret;

	if (!pc_camcc) {
		printf("PANDORA CAMERA: C-2b-w6 skipped (camcc unmapped)\n");
		return;
	}
	cbcr_before = pc_rd(pc_camcc, PC_CCI0_CBCR);
	cmd_before  = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	cfg_before  = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);
	printf("PANDORA CAMERA: C-2b-w6 diag before: cbcr=%#x cmd_rcgr=%#x "
	    "cfg_rcgr=%#x root_off=%s src_sel=%u src_div=%u hw_clk_ctrl=%s\n",
	    cbcr_before, cmd_before, cfg_before,
	    (cmd_before & PC_CMD_ROOT_OFF) ? "yes" : "no",
	    (unsigned)((cfg_before & PC_CFG_SRC_SEL_MASK) >> PC_CFG_SRC_SEL_SHIFT),
	    (unsigned)(cfg_before & PC_CFG_SRC_DIV_MASK),
	    (cfg_before & PC_CFG_HW_CLK_CTRL) ? "yes" : "no");

	cfg_new = (cfg_before &
	    ~(PC_CFG_SRC_SEL_MASK | PC_CFG_SRC_DIV_MASK | PC_CFG_MODE_MASK |
	      PC_CFG_HW_CLK_CTRL)) |
	    (2u << PC_CFG_SRC_SEL_SHIFT) | (16u << 0) | PC_CFG_HW_CLK_CTRL;

	/* Phase A: reproduce w5. */
	pc_step("w6 branch on", PC_CAMCC_PA + PC_CCI0_CBCR);
	pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before | PC_CBCR_ENABLE);
	if (pc_wait_branch_on("w6", PC_CCI0_CBCR) != 0) {
		printf("PANDORA CAMERA: C-2b-w6 branch did NOT come up; abort "
		    "(no CFG write issued)\n");
		pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before);
		return;
	}
	pc_step("w6 force-enable root", PC_CAMCC_PA + PC_CCI0_CMD_RCGR);
	pc_wr(pc_camcc, PC_CCI0_CMD_RCGR,
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) | PC_CMD_ROOT_EN);
	printf("PANDORA CAMERA: C-2b-w6 A force-enable cmd_rcgr=%#x\n",
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR));
	pc_step("w6 A CFG write", PC_CAMCC_PA + PC_CCI0_CFG_RCGR);
	pc_wr(pc_camcc, PC_CCI0_CFG_RCGR, cfg_new);
	pc_wr(pc_camcc, PC_CCI0_CMD_RCGR,
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) | PC_CMD_UPDATE);
	upd_ret = ETIMEDOUT;
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (!(pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) & PC_CMD_UPDATE)) {
			upd_ret = 0;
			break;
		}
		pc_sleep(1);
	}
	v = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	update_acked = !(v & PC_CMD_UPDATE);
	printf("PANDORA CAMERA: C-2b-w6 A reproduce: update_config ret=%d "
	    "cmd_rcgr=%#x cfg_rcgr=%#x update_acked=%s\n", upd_ret, v,
	    pc_rd(pc_camcc, PC_CCI0_CFG_RCGR), update_acked ? "yes" : "no");

	/* Phase B (H2): explicit 0-write to clear a stuck CMD_UPDATE. */
	if (!update_acked) {
		pc_step("w6 B H2 explicit clear", PC_CAMCC_PA + PC_CCI0_CMD_RCGR);
		pc_wr(pc_camcc, PC_CCI0_CMD_RCGR, v & ~PC_CMD_UPDATE);
		v = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
		h2_clear_worked = !(v & PC_CMD_UPDATE);
		printf("PANDORA CAMERA: C-2b-w6 B H2 explicit CMD_UPDATE clear: "
		    "cmd_rcgr=%#x h2_clear_worked=%s\n", v,
		    h2_clear_worked ? "yes" : "no");
	}

	/* Phase C (H5): CMD_UPDATE with HW_CLK_CTRL cleared in CFG. */
	pc_step("w6 C H5 cfg w/o HW_CLK_CTRL", PC_CAMCC_PA + PC_CCI0_CFG_RCGR);
	pc_wr(pc_camcc, PC_CCI0_CFG_RCGR, cfg_new & ~PC_CFG_HW_CLK_CTRL);
	printf("PANDORA CAMERA: C-2b-w6 C H5 writing cfg_rcgr=%#x "
	    "(HW_CLK_CTRL cleared)\n", cfg_new & ~PC_CFG_HW_CLK_CTRL);
	pc_wr(pc_camcc, PC_CCI0_CMD_RCGR,
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) | PC_CMD_UPDATE);
	upd_ret = ETIMEDOUT;
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (!(pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) & PC_CMD_UPDATE)) {
			upd_ret = 0;
			break;
		}
		pc_sleep(1);
	}
	v = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	h5_acked = !(v & PC_CMD_UPDATE);
	printf("PANDORA CAMERA: C-2b-w6 C H5 update w/o HW_CLK_CTRL: ret=%d "
	    "cmd_rcgr=%#x cfg_rcgr=%#x h5_acked=%s\n", upd_ret, v,
	    pc_rd(pc_camcc, PC_CCI0_CFG_RCGR), h5_acked ? "yes" : "no");
	if (!h5_acked) {
		pc_wr(pc_camcc, PC_CCI0_CMD_RCGR, v & ~PC_CMD_UPDATE);
		printf("PANDORA CAMERA: C-2b-w6 C H5 explicit clear -> %#x\n",
		    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR));
	}

	/* Phase D (H1/H4): branch off->on with HW_CLK_CTRL CFG restored. */
	pc_step("w6 D H1 cfg restore", PC_CAMCC_PA + PC_CCI0_CFG_RCGR);
	pc_wr(pc_camcc, PC_CCI0_CFG_RCGR, cfg_new);
	printf("PANDORA CAMERA: C-2b-w6 D H1/H4 branch off->on with cfg=%#x\n",
	    cfg_new);
	pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before);                 /* off */
	pc_sleep(1);
	pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before | PC_CBCR_ENABLE); /* on */
	h1_clock_ran = (pc_wait_branch_on("w6-h1", PC_CCI0_CBCR) == 0);
	printf("PANDORA CAMERA: C-2b-w6 D H1/H4 branch_reload: clock_running=%s "
	    "cmd_rcgr=%#x cfg_rcgr=%#x cbcr=%#x\n",
	    h1_clock_ran ? "yes" : "no", pc_rd(pc_camcc, PC_CCI0_CMD_RCGR),
	    pc_rd(pc_camcc, PC_CCI0_CFG_RCGR), pc_rd(pc_camcc, PC_CCI0_CBCR));
	/* D2: retry CMD_UPDATE once after the reload. */
	pc_wr(pc_camcc, PC_CCI0_CMD_RCGR,
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) | PC_CMD_UPDATE);
	upd_ret = ETIMEDOUT;
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (!(pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) & PC_CMD_UPDATE)) {
			upd_ret = 0;
			break;
		}
		pc_sleep(1);
	}
	v = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	h1d2_acked = !(v & PC_CMD_UPDATE);
	printf("PANDORA CAMERA: C-2b-w6 D2 CMD_UPDATE after reload: ret=%d "
	    "cmd_rcgr=%#x h1d2_acked=%s\n", upd_ret, v,
	    h1d2_acked ? "yes" : "no");
	if (!h1d2_acked) {
		pc_wr(pc_camcc, PC_CCI0_CMD_RCGR, v & ~PC_CMD_UPDATE);
	}

	/* Phase E (H3): read-only PLL0 output-enable dump. */
	printf("PANDORA CAMERA: C-2b-w6 E H3 PLL0 dump (read-only): mode=%#x "
	    "state=%#x status=%#x l_val=%#x user_ctl=%#x user_ctl_u=%#x\n",
	    pc_rd(pc_camcc, PC_PLL0_MODE), pc_rd(pc_camcc, PC_PLL0_STATE),
	    pc_rd(pc_camcc, PC_PLL0_STATUS), pc_rd(pc_camcc, PC_PLL0_L_VAL),
	    pc_rd(pc_camcc, PC_PLL0_USER_CTL),
	    pc_rd(pc_camcc, PC_PLL0_USER_CTL_U));
	pc_w3_controller("w6-diag");

	/* Phase F: rollback to the idle parked state (w3's 0x80000000). */
	pc_step("w6 rollback", PC_CAMCC_PA + PC_CCI0_CFG_RCGR);
	pc_wr(pc_camcc, PC_CCI0_CFG_RCGR, cfg_before);
	pc_wr(pc_camcc, PC_CCI0_CMD_RCGR,
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) | PC_CMD_UPDATE);
	upd_ret = ETIMEDOUT;
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (!(pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) & PC_CMD_UPDATE)) {
			upd_ret = 0;
			break;
		}
		pc_sleep(1);
	}
	v = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	if (v & PC_CMD_UPDATE) {
		pc_wr(pc_camcc, PC_CCI0_CMD_RCGR, v & ~PC_CMD_UPDATE);
		printf("PANDORA CAMERA: C-2b-w6 rollback: CMD_UPDATE frozen, "
		    "explicit clear -> %#x\n", pc_rd(pc_camcc, PC_CCI0_CMD_RCGR));
	}
	pc_wr(pc_camcc, PC_CCI0_CMD_RCGR,
	    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) & ~PC_CMD_ROOT_EN);
	pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before);
	v = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	cfg_new = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);   /* reuse as cfg_restored */
	{
		bool root_reparked = (v & PC_CMD_ROOT_OFF) != 0;
		bool cmd_clear = !(v & (PC_CMD_UPDATE | PC_CMD_ROOT_EN));
		bool clean = root_reparked && cmd_clear && (cfg_new == cfg_before);
		printf("PANDORA CAMERA: C-2b-w6 cleanup: cmd_rcgr=%#x (entry=%#x) "
		    "cfg_rcgr=%#x (entry=%#x) root_reparked=%s cmd_bits_clear=%s "
		    "rb_update=%d -> %s\n",
		    v, cmd_before, cfg_new, cfg_before,
		    root_reparked ? "yes" : "no", cmd_clear ? "yes" : "no",
		    upd_ret, clean ? "CLEAN" : "LEFTOVER (probe changed CCI0 RCG state)");
		printf("PANDORA CAMERA: C-2b-w6 result: A_update_acked=%s "
		    "B_h2_explicit_clear=%s C_h5_acked_no_hwctl=%s "
		    "D_branch_reload_clock=%s D2_update_after_reload=%s "
		    "rollback=%s\n",
		    update_acked ? "yes" : "no",
		    h2_clear_worked ? "yes" : "no",
		    h5_acked ? "yes" : "no",
		    h1_clock_ran ? "yes" : "no",
		    h1d2_acked ? "yes" : "no",
		    clean ? "CLEAN" : "LEFTOVER");
	}
}

/* C-2b-w7 (Path A): I2C bus probe on the XO/div1 CCI0 clock. No PLL write.
 *
 * Rationale (see CAMERA_C2B_RCG_CCI_INPUTS.md 閹?.1): the 37.5 MHz
 * PLL0_OUT_EVEN source is gated off (PLL0 outputs disabled), so the RCG
 * source switch cannot succeed yet. Instead of touching the PLL, use the
 * CCI clock that is already running (XO/div1, 19.2 MHz) with the upstream
 * driver's own 19.2 MHz timing table, and attempt chip-ID reads.
 *
 * Writes ONLY: CCI0 branch CBCR (as w2), CCI0 timing registers
 * (SCL/SDA/MISC_CTL for M0 and M1), CCI queue/IRQ/RESET registers,
 * then restores everything in reverse. No PLL / RCG / rail / GPIO /
 * sensor register write beyond the chip-ID read itself.
 *
 * Targets (from CAMERA_C2B_VENDOR_SENSOR_INPUTS.md):
 *   CCI0 M0 (master 0): tele s5khpe   slave 0x5a  expect 0x1b7e
 *   CCI0 M1 (master 1): wide ovx10500u slave 0x20 expect 0x5058
 * Chip-ID register assumed 0x0000 (16-bit, common convention; s5kjn5
 * upstream driver confirms CCI_REG16(0x0000)).
 */
#define PC_CCI_RESET_CMD        0x004u
#define PC_CCI_RESET_CMD_MASK   0x0f73f3f7u
#define PC_CCI_QUEUE_START      0x008u
#define PC_CCI_HALT_REQ         0x034u
#define PC_CCI_SDA_CTL_1(m)     (0x108u + 0x100u * (m))
#define PC_CCI_SDA_CTL_2(m)     (0x10cu + 0x100u * (m))
#define PC_CCI_MISC_CTL(m)      (0x110u + 0x100u * (m))
#define PC_CCI_READ_DATA(m)     (0x118u + 0x100u * (m))


#define PC_CCI_IRQ_GLOBAL_CLEAR_CMD 0xc00u
#define PC_CCI_IRQ_CLEAR_0          0xc08u
#define PC_CCI_I2C_SET_PARAM    1u
#define PC_CCI_I2C_REPORT       8u
#define PC_CCI_I2C_WRITE        9u
#define PC_CCI_I2C_READ         10u
#define PC_CCI_I2C_REPORT_IRQ_EN 0x100u
#define PC_CCI_I2C_LOCK         6u   /* vendor cam_cci: queue LOCK  (seen 0x510:0x6) */
#define PC_CCI_I2C_UNLOCK       7u   /* vendor cam_cci: queue UNLOCK(seen 0x510:0x7) */


/* 19.2 MHz Standard-mode timing (i2c-qcom-cci.c cci_hw_params[19.2][STD]). */
#define PC_T_THIGH   78u
#define PC_T_TLOW    114u
#define PC_T_SSU_STO 28u
#define PC_T_SSU_STA 28u
#define PC_T_THD_DAT 10u
#define PC_T_THD_STA 77u
#define PC_T_TBUF    118u
#define PC_T_TRDHLD  6u
#define PC_T_TSP     1u

static uint32_t
pc_cci_load_word(uint32_t b0, uint32_t b1, uint32_t b2, uint32_t b3)
{
	return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
}

/* Wait for a CCI IRQ status bit (bounded poll). Returns 0 on success. */
static uint32_t pc_cci_last_irq;	/* last IRQ_STATUS seen by any wait (diag) */
/* v93: the burst path waits for REPORT only. Count NACK/timeout so a replay
 * that silently loses register writes can be told apart from one that does
 * not. Reset before each wide-table replay and printed after it. */
static uint32_t pc_cci_burst_report, pc_cci_burst_nack, pc_cci_burst_timeout;
/* v95: `0xFFFF` entries are the sensor's data-port writes (a 0x3288 page/bank
 * select precedes each 929-word run). They MUST be replayed: every historical
 * build that skipped them (applied=6944 skipped=7432, 22 boot logs) produced
 * zero CPHY activity, while full replay (14376) produced frames in 44/57 boot
 * logs. The counter below now records how many payload words were *sent*. */
static uint32_t pc_cci_payload_sent;
static int
pc_cci_wait_irq(vm_offset_t cci, uint32_t mask)
{
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		uint32_t s = pc_rd(cci, PC_CCI_IRQ_STATUS_0);
		pc_cci_last_irq = s;
		if (s & mask) {
			/* clear: global clear + W1C */
			pc_wr(cci, PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
			pc_wr(cci, PC_CCI_IRQ_CLEAR_0, s & mask);
			return 0;
		}
		pc_sleep(1);
	}
	return ETIMEDOUT;
}

/* Issue a 2-byte register read (reg 0x0000) on the given CCI master.
 * Uses QUEUE_0 for the register-address write, QUEUE_1 for the data read.
 * Returns 0 on success and stores the 16-bit big-endian value in *out. */
static int
pc_cci_read_reg16(vm_offset_t cci, unsigned master, uint8_t slave,
    uint16_t *out)
{
	uint32_t v, cur, buf;
	int ret;
	unsigned words;

	/* --- write: set register address 0x0000 (2 bytes) --- */
	pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
	    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave & 0x7fu) << 4);
	/* WRITE cmd + 2 data bytes (0x00,0x00) packed into one word */
	pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
	    pc_cci_load_word(PC_CCI_I2C_WRITE | (2u << 4), 0x00u, 0x00u, 0x00u));
	/* REPORT with IRQ */
	pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);

	pc_wr(cci, PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(cci, PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	cur = pc_rd(cci, PC_CCI_Qn_CUR_WORD_CNT(master, 0));
	printf("PANDORA CAMERA: w7 M%u write cur_words=%u slave=%#x\n",
	    master, cur, slave);
	if (cur == 0 || cur > 32u) {
		printf("PANDORA CAMERA: w7 M%u write queue empty/overflow\n", master);
		return EINVAL;
	}
	pc_wr(cci, PC_CCI_Qn_EXEC_WORD_CNT(master, 0), cur);
	pc_wr(cci, PC_CCI_QUEUE_START, 1u << (master * 2u + 0u));
	ret = pc_cci_wait_irq(cci, 1u << (4u + master * 12u));  /* Q0: M0=BIT(4),M1=BIT(16) */
	if (ret != 0) {
		printf("PANDORA CAMERA: w7 M%u write IRQ timeout (status=%#x)\n",
		    master, pc_rd(cci, PC_CCI_IRQ_STATUS_0));
		return ret;
	}
	v = pc_rd(cci, PC_CCI_Qn_REPORT_STATUS(master, 0));
	printf("PANDORA CAMERA: w7 M%u write report_status=%#x\n", master, v);

	/* --- read: 2 bytes from current register pointer --- */
	pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 1),
	    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave & 0x7fu) << 4);
	pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 1),
	    PC_CCI_I2C_READ | (2u << 4));
	pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 1),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);

	pc_wr(cci, PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(cci, PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	cur = pc_rd(cci, PC_CCI_Qn_CUR_WORD_CNT(master, 1));
	printf("PANDORA CAMERA: w7 M%u read cur_words=%u\n", master, cur);
	if (cur == 0 || cur > 32u) {
		printf("PANDORA CAMERA: w7 M%u read queue empty/overflow\n", master);
		return EINVAL;
	}
	pc_wr(cci, PC_CCI_Qn_EXEC_WORD_CNT(master, 1), cur);
	pc_wr(cci, PC_CCI_QUEUE_START, 1u << (master * 2u + 1u));
	ret = pc_cci_wait_irq(cci, 1u << (8u + master * 12u));  /* Q1: M0=BIT(8),M1=BIT(20) */
	if (ret != 0) {
		printf("PANDORA CAMERA: w7 M%u read IRQ timeout (status=%#x)\n",
		    master, pc_rd(cci, PC_CCI_IRQ_STATUS_0));
		return ret;
	}
	v = pc_rd(cci, PC_CCI_Qn_REPORT_STATUS(master, 1));
	words = pc_rd(cci, PC_CCI_READ_BUF_LEVEL(master));
	buf = words ? pc_rd(cci, PC_CCI_READ_DATA(master)) : 0;
	printf("PANDORA CAMERA: w7 M%u read report_status=%#x buf_level=%u "
	    "read_data=%#x\n", master, v, words, buf);
	/* read_data layout: first byte is status, following bytes are payload */
	if (words >= 1) {
		*out = (uint16_t)(((buf >> 8) & 0xffu) << 8) | (uint16_t)((buf >> 16) & 0xffu);
		/* bytes: [0]=status,[1]=first data,[2]=second data in little-endian word */
		*out = (uint16_t)((buf >> 8) & 0xffu) | (uint16_t)(((buf >> 16) & 0xffu) << 8);
		return 0;
	}
	return EIO;
}

static void __unused
pc_w7_i2c_probe(void)
{
	uint32_t cbcr_before, cmd_before, cfg_before;
	uint32_t scl0, sda0_0, sda1_0, sda2_0, misc0;
	uint32_t scl1, sda0_1, sda1_1, sda2_1, misc1;
	uint16_t id;
	int ret;
	bool branch_up = false;

	if (!pc_camcc || !pc_cci[0]) {
		printf("PANDORA CAMERA: C-2b-w7 skipped (camcc or cci unmapped)\n");
		return;
	}
	cbcr_before = pc_rd(pc_camcc, PC_CCI0_CBCR);
	cmd_before  = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	cfg_before  = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);
	printf("PANDORA CAMERA: C-2b-w7 I2C probe (XO/div1 timing, no PLL write) "
	    "before: cbcr=%#x cmd_rcgr=%#x cfg_rcgr=%#x\n",
	    cbcr_before, cmd_before, cfg_before);

	/* 1. branch on */
	pc_step("w7 CCI0 branch", PC_CAMCC_PA + PC_CCI0_CBCR);
	pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before | PC_CBCR_ENABLE);
	branch_up = (pc_wait_branch_on("w7", PC_CCI0_CBCR) == 0);
	if (!branch_up) {
		printf("PANDORA CAMERA: C-2b-w7 branch did NOT come up; abort\n");
		pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before);
		return;
	}

	/* 2. save original timing */
	scl0   = pc_rd(pc_cci[0], PC_CCI_SCL_CTL(0));
	sda0_0 = pc_rd(pc_cci[0], PC_CCI_SDA_CTL_0(0));
	sda1_0 = pc_rd(pc_cci[0], PC_CCI_SDA_CTL_1(0));
	sda2_0 = pc_rd(pc_cci[0], PC_CCI_SDA_CTL_2(0));
	misc0  = pc_rd(pc_cci[0], PC_CCI_MISC_CTL(0));
	scl1   = pc_rd(pc_cci[0], PC_CCI_SCL_CTL(1));
	sda0_1 = pc_rd(pc_cci[0], PC_CCI_SDA_CTL_0(1));
	sda1_1 = pc_rd(pc_cci[0], PC_CCI_SDA_CTL_1(1));
	sda2_1 = pc_rd(pc_cci[0], PC_CCI_SDA_CTL_2(1));
	misc1  = pc_rd(pc_cci[0], PC_CCI_MISC_CTL(1));
	printf("PANDORA CAMERA: w7 timing before: M0 scl=%#x sda0=%#x sda1=%#x "
	    "sda2=%#x misc=%#x\n", scl0, sda0_0, sda1_0, sda2_0, misc0);
	printf("PANDORA CAMERA: w7 timing before: M1 scl=%#x sda0=%#x sda1=%#x "
	    "sda2=%#x misc=%#x\n", scl1, sda0_1, sda1_1, sda2_1, misc1);

	/* 3. write 19.2 MHz Standard timing to M0 and M1 */
	pc_step("w7 timing write", PC_CCI_PA(0) + PC_CCI_SCL_CTL(0));
	for (unsigned m = 0; m < 2; m++) {
		pc_wr(pc_cci[0], PC_CCI_SCL_CTL(m),
		    PC_T_THIGH << 16 | PC_T_TLOW);
		pc_wr(pc_cci[0], PC_CCI_SDA_CTL_0(m),
		    PC_T_SSU_STO << 16 | PC_T_SSU_STA);
		pc_wr(pc_cci[0], PC_CCI_SDA_CTL_1(m),
		    PC_T_THD_DAT << 16 | PC_T_THD_STA);
		pc_wr(pc_cci[0], PC_CCI_SDA_CTL_2(m), PC_T_TBUF);
		pc_wr(pc_cci[0], PC_CCI_MISC_CTL(m),
		    0x100u | PC_T_TRDHLD << 4 | PC_T_TSP);  /* SCL_STRETCH_EN */
	}
	printf("PANDORA CAMERA: w7 timing written: scl=%#x sda0=%#x sda1=%#x "
	    "sda2=%#x misc=%#x (19.2MHz Standard)\n",
	    PC_T_THIGH << 16 | PC_T_TLOW, PC_T_SSU_STO << 16 | PC_T_SSU_STA,
	    PC_T_THD_DAT << 16 | PC_T_THD_STA, PC_T_TBUF,
	    0x100u | PC_T_TRDHLD << 4 | PC_T_TSP);

	/* 4. enable report IRQs */
	pc_wr(pc_cci[0], PC_CCI_IRQ_MASK_0,
	    0x1u | 0x10u | 0x100u | 0x1000u | 0x10000u | 0x100000u);
	/* CCI controller reset (mirrors cci_reset() in i2c-qcom-cci.c):
	 * write RESET_CMD_MASK, poll IRQ_STATUS_0 for RST_DONE_ACK (BIT 24). */
	{
		uint32_t rst_st;
		pc_step("w7 CCI reset", PC_CCI_PA(0) + PC_CCI_RESET_CMD);
		pc_wr(pc_cci[0], PC_CCI_RESET_CMD, PC_CCI_RESET_CMD_MASK);
		for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
			rst_st = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
			if (rst_st & PC_BIT(24)) {
				printf("PANDORA CAMERA: w7 CCI reset done (status=%#x)\n",
				    rst_st);
				break;
			}
			pc_sleep(1);
		}
		if (!(rst_st & PC_BIT(24))) {
			printf("PANDORA CAMERA: w7 CCI reset ACK timeout (status=%#x) "
			    "continuing anyway\n", rst_st);
		}
	}
	/* clear stale status via global clear + W1C */
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	pc_wr(pc_cci[0], PC_CCI_IRQ_STATUS_0, 0xffffffffu);

	/* 5. try chip-ID reads */
	{
		static const struct {
			unsigned master;
			uint8_t slave;
			uint16_t expect;
			const char *name;
		} tgts[] = {
			{ 0, 0x5a, 0x1b7e, "tele s5khpe" },
			{ 1, 0x20, 0x5058, "wide ovx10500u" },
		};
		for (unsigned t = 0; t < sizeof(tgts) / sizeof(tgts[0]); t++) {
			printf("PANDORA CAMERA: w7 try M%u slave=%#x (%s) "
			    "expect=%#x\n", tgts[t].master, tgts[t].slave,
			    tgts[t].name, tgts[t].expect);
			id = 0;
			ret = pc_cci_read_reg16(pc_cci[0], tgts[t].master,
			    tgts[t].slave, &id);
			if (ret == 0 && id == tgts[t].expect) {
				printf("PANDORA CAMERA: w7 M%u %s -> CHIP ID MATCH "
				    "(%#x)\n", tgts[t].master, tgts[t].name, id);
			} else if (ret == 0) {
				printf("PANDORA CAMERA: w7 M%u %s -> chip_id=%#x "
				    "(expect %#x) MISMATCH\n", tgts[t].master,
				    tgts[t].name, id, tgts[t].expect);
			} else {
				printf("PANDORA CAMERA: w7 M%u %s -> no response "
				    "(ret=%d) NACK/timeout\n", tgts[t].master,
				    tgts[t].name, ret);
			}
		}
	}

	/* 6. restore timing */
	pc_step("w7 timing restore", PC_CCI_PA(0) + PC_CCI_SCL_CTL(0));
	pc_wr(pc_cci[0], PC_CCI_SCL_CTL(0), scl0);
	pc_wr(pc_cci[0], PC_CCI_SDA_CTL_0(0), sda0_0);
	pc_wr(pc_cci[0], PC_CCI_SDA_CTL_1(0), sda1_0);
	pc_wr(pc_cci[0], PC_CCI_SDA_CTL_2(0), sda2_0);
	pc_wr(pc_cci[0], PC_CCI_MISC_CTL(0), misc0);
	pc_wr(pc_cci[0], PC_CCI_SCL_CTL(1), scl1);
	pc_wr(pc_cci[0], PC_CCI_SDA_CTL_0(1), sda0_1);
	pc_wr(pc_cci[0], PC_CCI_SDA_CTL_1(1), sda1_1);
	pc_wr(pc_cci[0], PC_CCI_SDA_CTL_2(1), sda2_1);
	pc_wr(pc_cci[0], PC_CCI_MISC_CTL(1), misc1);

	/* 7. branch off */
	pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before);
	cmd_before = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	cfg_before = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);
	printf("PANDORA CAMERA: C-2b-w7 cleanup: cbcr=%#x cmd_rcgr=%#x "
	    "cfg_rcgr=%#x (RCG untouched by w7)\n",
	    pc_rd(pc_camcc, PC_CCI0_CBCR), cmd_before, cfg_before);
	printf("PANDORA CAMERA: C-2b-w7 result: branch_up=yes "
	    "(timing + I2C queue probe done, no PLL write)\n");
}

/* pandora_adsp.c exports pandora_rpmh_resource(name, offset, value).
 * offset 0 = voltage mV, offset 4 = enable, offset 8 = mode. */
extern int pandora_rpmh_resource(const char *, uint32_t, uint32_t);
extern bool pandora_log_sync(void);
static void pc_csiphy_mark(const char *);

/* TLMM GPIO write (replicates pt_gpio in pandora_touch.c exactly).
 * n = pin, func = 0 for GPIO, pull = 0/1/2, ma = drive in mA, out = 0/1/-1. */
static void
pc_gpio_set(unsigned n, unsigned func, unsigned pull, unsigned ma, int out)
{
	uint32_t ctl;
	if (out >= 0) {
		pc_wr(pc_tlmm, PC_GPIO(n) + 4, out ? 2u : 0u);
	}
	ctl = pc_rd(pc_tlmm, PC_GPIO(n)) & ~0x3ffu;
	ctl |= pull | (func << 2) | ((ma / 2 - 1) << 6) | (out >= 0 ? 0x200u : 0u);
	if (ctl & (1u << 11)) {
		ctl |= 1u << 12;
	}
	pc_wr(pc_tlmm, PC_GPIO(n), ctl);
}

/* C-2b-w23: bit-bang I2C on the TLMM pads, bypassing the CCI controller.
 * Ten rounds of register-level fixes (reset, pinmux, timing, MCLK, voltages,
 * PLL0, tele GPIOs) all took effect but the controller still reports NACK on
 * every address. NACK only means "no device drove SDA low on the 9th clock".
 * So drive SDA/SCL as open-drain GPIOs and look for an ACK directly on the
 * wire: if a slave ACKs here the fault is CCI configuration; if none does,
 * the fault is sensor power / clock / pin mapping (or the pads are not the
 * ones the sensor is wired to). Read-only towards the sensor: address byte
 * plus STOP, no register writes. */
static void
pc_bb_set(unsigned n, int high)
{
	/* high = release the pad (input + internal pull-up); low = drive 0 */
	if (high)
		pc_gpio_set(n, 0, 3, 2, -1); /* func=0 GPIO, no OE, pull-up */
	else
		pc_gpio_set(n, 0, 0, 2, 0);  /* func=0 GPIO, OE, output low */
}

/* C-2b-w24: verify whether w23's scattered ACKs are real devices.
 * w23 saw 10 ACKs but they included reserved address 0x0c, the DT sensor
 * addresses (0x20 wide / 0x5a tele) were absent, and 0x10 ACKed under GPIO
 * while the CCI controller reported NACK for the same address. Decide with:
 *   (1) a no-START control: release SDA, toggle SCL 9x, SDA must stay high;
 *   (2) pre/post sampling around the 9th SCL rising edge -- a real slave
 *       drives SDA low only after the clock edge (pre=1, post=0), whereas a
 *       slow pull-up shows pre=0 already;
 *   (3) three full sweeps: a real device ACKs at the same address every time.
 * Longer settle times than w23 (3 ms) to rule out rise-time artifacts. */
static void
pc_bb_probe(unsigned sda, unsigned scl, const char *tag,
    const uint8_t *addrs, unsigned naddrs)
{
	unsigned round;

	pc_bb_set(sda, 1);
	pc_bb_set(scl, 1);
	pc_sleep(5);
	printf("PANDORA CAMERA: w26 %s idle SDA=%#x SCL=%#x\n", tag,
	    pc_rd(pc_tlmm, PC_GPIO(sda) + 4), pc_rd(pc_tlmm, PC_GPIO(scl) + 4));

	/* Control A: no START, no address, SDA released for 9 clocks.
	 * SDA must stay high the whole time. Any low here means the bus is
	 * floating / weakly pulled and every following "ACK" is bogus. */
	{
		unsigned lows = 0;
		for (unsigned i = 0; i < 9; i++) {
			pc_bb_set(scl, 0);
			pc_sleep(3);
			pc_bb_set(scl, 1);
			pc_sleep(3);
			if ((pc_rd(pc_tlmm, PC_GPIO(sda) + 4) & 1u) == 0)
				lows++;
		}
		pc_bb_set(scl, 0);
		pc_sleep(3);
		printf("PANDORA CAMERA: w26 %s CONTROL(no START): %u/9 low samples "
		    "(expect 0)\n", tag, lows);
	}

	for (round = 0; round < 3; round++) {
		unsigned hits = 0, pre_low = 0;
		for (unsigned ai = 0; ai < naddrs; ai++) {
			unsigned a = addrs[ai];
			uint8_t byte = (uint8_t)(a << 1); /* write direction */
			uint32_t pre, post, bus_free;

			/* START: SDA falls while SCL is high */
			pc_bb_set(sda, 0);
			pc_sleep(3);
			pc_bb_set(scl, 0);
			pc_sleep(3);

			for (int i = 7; i >= 0; i--) {
				pc_bb_set(sda, (byte >> i) & 1u);
				pc_sleep(3);
				pc_bb_set(scl, 1);
				pc_sleep(3);
				pc_bb_set(scl, 0);
				pc_sleep(3);
			}

			/* 9th clock (ACK). NOTE: a real slave starts driving SDA low
			 * right after the 8th falling edge, i.e. BEFORE the 9th rising
			 * edge -- so pre=0 is the NORMAL electrical signature of an
			 * ACK, not a pull-up failure. w24 mislabelled this. */
			pc_bb_set(sda, 1);
			pc_sleep(3);
			pre = pc_rd(pc_tlmm, PC_GPIO(sda) + 4) & 1u;
			pc_bb_set(scl, 1);
			pc_sleep(3);
			post = pc_rd(pc_tlmm, PC_GPIO(sda) + 4) & 1u;
			pc_bb_set(scl, 0);
			pc_sleep(3);

			/* STOP. w25 clocked out an extra data byte here and left SDA
			 * pinned low, so every later address (including the 0x08/0x77
			 * controls) read back post=0. Do NOT add clocks past the ACK. */
			pc_bb_set(sda, 0);
			pc_sleep(3);
			pc_bb_set(scl, 1);
			pc_sleep(3);
			pc_bb_set(sda, 1);
			pc_sleep(3);
			bus_free = pc_rd(pc_tlmm, PC_GPIO(sda) + 4) & 1u;

			if (pre == 0)
				pre_low++;
			if (post == 0) {
				hits++;
				printf("PANDORA CAMERA: w26 %s r%u addr=%#x post=0 pre=%u "
				    "bus_free=%u %s\n", tag, round, a, pre,
				    bus_free,
				    bus_free == 1u ? "ACK_BUS_RELEASED" : "STUCK_LOW");
			}
		}
		printf("PANDORA CAMERA: w26 %s round %u done: %u post=0 hits, "
		    "%u pre=0 (normal for ACK)\n", tag, round, hits, pre_low);
	}
}

/* C-2b-w28: bring CAMCC PLL0 up per upstream camcc-kaanapali.c
 * cam_cc_pll0_config, then switch the CCI0 RCG from XO/19.2MHz to
 * PLL0_OUT_EVEN/16 = 37.5MHz. That is what the working Android camera uses
 * (clk_summary measured 37500000). w5 failed only because PLL0 outputs were
 * gated; here we enable the PLL first. CMD_UPDATE timeout rolls CFG back and
 * continues on XO instead of aborting.
 */
static int
pc_cci_clk_37mhz(void)
{
	uint32_t cfg0, cmd, st, mode0, opmode0;
	unsigned i;

	/* Idempotent guard: the probe bringup already configures PLL0+CCI0,
	 * and pc_sensor_power_up() calls this a second time. The w35 log proved
	 * that re-running the full sequence on a LIVE clock tree kills CCI0:
	 * re-writing PLL0 config/L/alpha while it feeds CCI0 glitches the PLL,
	 * after which queue loads read back CUR_WORD_CNT=0 and IRQ stays 0
	 * (all CCI register writes dropped) while the 0.4s probe reads worked.
	 * If the tree is already in the 37.5 MHz state, leave it untouched. */
	{
		uint32_t mode = pc_rd(pc_camcc, 0x00);
		uint32_t opmode = pc_rd(pc_camcc, 0x04);
		if ((opmode & 0x1u) && ((mode & 0x5u) == 0x5u) &&
		    pc_rd(pc_camcc, PC_CCI0_CFG_RCGR) == 0x0010021fu &&
		    (pc_rd(pc_camcc, PC_CCI0_CBCR) & PC_CBCR_ENABLE) != 0) {
			printf("PANDORA CAMERA: clk37 already configured "
			    "(mode=%#x opmode=%#x), skip reconfig\n", mode, opmode);
			return 1;
		}
	}

	mode0 = pc_rd(pc_camcc, 0x00);
	opmode0 = pc_rd(pc_camcc, 0x04);
	cfg0 = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);
	printf("PANDORA CAMERA: w28 CCI0 BEFORE cfg=%#x cmd=%#x cbcr=%#x\n",
	    cfg0, pc_rd(pc_camcc, PC_CCI0_CMD_RCGR),
	    pc_rd(pc_camcc, PC_CCI0_CBCR));
	printf("PANDORA CAMERA: w28 PLL0 BEFORE mode=%#x opmode=%#x status=%#x "
	    "l=%#x alpha=%#x user=%#x cfgctl=%#x\n",
	    pc_rd(pc_camcc, 0x00), pc_rd(pc_camcc, 0x04), pc_rd(pc_camcc, 0x0c),
	    pc_rd(pc_camcc, 0x10), pc_rd(pc_camcc, 0x14), pc_rd(pc_camcc, 0x18),
	    pc_rd(pc_camcc, 0x20));

	/* cam_cc_pll0_config: 1200 MHz, TAYCAN_EKO_T register offsets.
	 * Skip entirely if the PLL is already running: rewriting config/L/alpha
	 * on a live PLL that already feeds CCI0 risks glitching it (w35 suspect),
	 * and the running values below match what we would write anyway. The
	 * RCG switch + CBCR enable after this block are still needed because the
	 * probe rollback parks CMD_RCGR and clears the CCI0 branch enable. */
	if (!((pc_rd(pc_camcc, 0x04) & 0x1u) &&
	    ((pc_rd(pc_camcc, 0x00) & 0x5u) == 0x5u))) {
		pc_wr(pc_camcc, 0x20, 0x25c400e7u);
		pc_wr(pc_camcc, 0x24, 0x0a8062e0u);
		pc_wr(pc_camcc, 0x28, 0xf51dea20u);
		pc_wr(pc_camcc, 0x10, 0x0044003eu); /* Android running: cal_l<<16 | l=0x3e */
		pc_wr(pc_camcc, 0x14, 0x8000u);
		pc_wr(pc_camcc, 0x18, 0x840fu);  /* Android running: PLL_OUT_MASK=0x7 */
		pc_wr(pc_camcc, 0x1c, 0x2u);
		/* w29: TAYCAN exposes PLL_STATUS_00..31; 0x0c is NOT a single lock
		 * register, so the w28c BIT(31) poll was reading the wrong object.
		 * Upstream trion_pll_is_enabled() = OPMODE.RUN && MODE.OUTCTRL.
		 * Android running: MODE low bits = 0x5 (OUTCTRL|RESET_N), OPMODE=1. */
		pc_wr(pc_camcc, 0x04, 0x1u);   /* OPMODE: PLL_RUN */
		for (i = 0; i < 20; i++)
			pc_sleep(1);
		pc_wr(pc_camcc, 0x00, pc_rd(pc_camcc, 0x00) | 0x5u);
	}
	st = pc_rd(pc_camcc, 0x0c);
	{
		uint32_t mode = pc_rd(pc_camcc, 0x00);
		uint32_t opmode = pc_rd(pc_camcc, 0x04);
		printf("PANDORA CAMERA: w29 PLL0 AFTER mode=%#x opmode=%#x state=%#x "
		    "status=%#x l=%#x user=%#x enabled=%s\n",
		    mode, opmode, pc_rd(pc_camcc, 0x08), st,
		    pc_rd(pc_camcc, 0x10), pc_rd(pc_camcc, 0x18),
		    ((opmode & 0x1u) && (mode & 0x1u)) ? "YES" : "NO");
		if (!((opmode & 0x1u) && (mode & 0x1u))) {
			pc_wr(pc_camcc, 0x00, mode0);
			pc_wr(pc_camcc, 0x04, opmode0);
			printf("PANDORA CAMERA: w29 PLL0 NOT ENABLED -> restored mode=%#x opmode=%#x\n",
			    mode0, opmode0);
			return 0;
		}
	}

	/* SRC_SEL=2 (PLL0_OUT_EVEN), SRC_DIV=16, HW_CLK_CTRL BIT(20) */
	pc_wr(pc_camcc, PC_CCI0_CFG_RCGR, 0x0010021fu); /* Android running value */
	pc_wr(pc_camcc, PC_CCI0_CMD_RCGR, 0x1u); /* UPDATE only; no ROOT_EN left set */
	for (i = 0; i < 100; i++) {
		cmd = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
		if (!(cmd & 0x1u))
			break;
		pc_sleep(1);
	}
	printf("PANDORA CAMERA: w29 CCI0 AFTER cfg=%#x cmd=%#x polls=%u -> %s\n",
	    pc_rd(pc_camcc, PC_CCI0_CFG_RCGR), cmd, i,
	    (cmd & 0x1u) ? "NOT_SWITCHED(CFG rolled back)" : "SWITCHED_37P5MHZ");
	if (cmd & 0x1u)
		pc_wr(pc_camcc, PC_CCI0_CFG_RCGR, cfg0);
	pc_wr(pc_camcc, PC_CCI0_CBCR,
	    pc_rd(pc_camcc, PC_CCI0_CBCR) | PC_CBCR_ENABLE);
	return (cmd & 0x1u) ? 0 : 1; /* 1 = CCI core is now 37.5 MHz */
}

/* C-2b-w25: trace the physical pads while the CCI controller runs a
 * transaction. GPIO bit-bang reaches devices on gpio109-112, yet the CCI
 * controller reports NACK on every address for 12 rounds. If CCI is really
 * wired to these pads (func=1), SDA/SCL must toggle during a transaction.
 * If they stay static, either func=1 is not the CCI0 I2C mux value or the
 * CCI core clock never started -- that would explain the discrepancy without
 * blaming sensor power. TLMM GPIO_IN reflects the pad level regardless of
 * the pin's function select, so this is a valid observation. */
static void
pc_cci_pad_trace(unsigned m, uint8_t slave)
{
	uint32_t sda = (m == 0) ? 109u : 111u;
	uint32_t scl = (m == 0) ? 110u : 112u;
	unsigned i;
	uint32_t ps = 2, pc = 2, s, c, exec;
	unsigned base_lo = 0, base_tog = 0;
	unsigned run_sda_lo = 0, run_scl_lo = 0, run_sda_tog = 0, run_scl_tog = 0;

	/* Baseline: bus idle, no transaction. */
	ps = pc = 2;
	for (i = 0; i < 2048; i++) {
		s = pc_rd(pc_tlmm, PC_GPIO(sda) + 4) & 1u;
		c = pc_rd(pc_tlmm, PC_GPIO(scl) + 4) & 1u;
		if (c == 0) base_lo++;
		if (ps != 2 && s != ps) base_tog++;
		if (pc != 2 && c != pc) base_tog++;
		ps = s; pc = c;
	}
	printf("PANDORA CAMERA: w25 PAD TRACE baseline M%u: scl_low=%u "
	    "toggles=%u (expect 0/0)\n", m, base_lo, base_tog);

	/* Queue a minimal one-byte WRITE to <slave> and watch the wires. */
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave << 4));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    pc_cci_load_word(PC_CCI_I2C_WRITE | (1u << 4), 0x00u, 0x00u, 0x00u));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
	exec = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 0));
	pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 0), exec);

	ps = pc = 2;
	pc_wr(pc_cci[0], PC_CCI_QUEUE_START, 1u << (m * 2u + 0u));
	for (i = 0; i < 4096; i++) {
		s = pc_rd(pc_tlmm, PC_GPIO(sda) + 4) & 1u;
		c = pc_rd(pc_tlmm, PC_GPIO(scl) + 4) & 1u;
		if (s == 0) run_sda_lo++;
		if (c == 0) run_scl_lo++;
		if (ps != 2 && s != ps) run_sda_tog++;
		if (pc != 2 && c != pc) run_scl_tog++;
		ps = s; pc = c;
	}
	printf("PANDORA CAMERA: w25 PAD TRACE active M%u addr=%#x: "
	    "sda_low=%u scl_low=%u sda_tog=%u scl_tog=%u irq=%#x\n",
	    m, slave, run_sda_lo, run_scl_lo, run_sda_tog, run_scl_tog,
	    pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0));
	printf("PANDORA CAMERA: w25 PAD TRACE verdict: %s\n",
	    (run_scl_tog > 2 || run_sda_tog > 2) ?
	    "CCI IS DRIVING THESE PADS" : "CCI NOT DRIVING THESE PADS (mux/clock)");
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
}

/* C-2b-w26: w25 proved the CCI controller IS driving gpio111/112
 * (active scl_tog=38 vs baseline 0), and a minimal 1-byte WRITE to 0x10
 * finished with irq=0x10000 = M1_Q0_REPORT and NO NACK bit. The very same
 * address in the scan reports BIT(29) NACK with cur_cmd=0x2a, which is
 * exactly CCI_I2C_READ(10)|(2<<4). So the NACK lives in the READ stage,
 * not in the address byte or sensor power. Compare two transaction shapes
 * on identical addresses in a single boot.
 */
/* C-2b-w27: w26 proved a CCI NACK halts the engine -- after the first
 * NACK every later transaction timed out (irq=0) and CUR_WORD_CNT kept
 * accumulating (3,4,6,9,12,15). The w16..w25 scan loops only cleared IRQ
 * between addresses, never reset the engine, so those "7 addresses all
 * NACK" results were NOT independent probes. Reset before EVERY transaction.
 */
static void
pc_cci_reset_engine(void)
{
	uint32_t st = 0;
	unsigned i;

	pc_wr(pc_cci[0], PC_CCI_RESET_CMD, PC_CCI_RESET_CMD_MASK);
	for (i = 0; i < 20; i++) {
		st = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
		if (st & PC_BIT(24)) /* RST_DONE_ACK */
			break;
		pc_sleep(1);
	}
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
}

/* w31: vendor CCI queue shape matrix.
 * Android cam_cci debug log (CAMERA_C2B_ANDROID_CCI_QUEUE.md) shows EVERY
 * transaction is a 5-word queue wrapped in LOCK(0x6)/UNLOCK(0x7): pure writes
 * on Q0, read-with-address on Q1, and cam_cci_set_clk_param() rewrites the
 * timing registers before EACH transaction. w1..w30 had neither the
 * LOCK/UNLOCK words nor per-transaction timing refresh.
 * One boot runs Q0/Q1 x lock/no-lock so we discriminate a whole shape class
 * instead of betting on a single guess. */
static void
pc_cci_refresh_timing(int clk37)
{
	static const uint32_t tim_19[5] = {
		78u << 16 | 114u, 28u << 16 | 28u, 10u << 16 | 77u, 118u, 0x161u
	};
	static const uint32_t tim_37[5] = {
		201u << 16 | 174u, 204u << 16 | 231u, 22u << 16 | 162u, 227u, 0x163u
	};
	const uint32_t *t = clk37 ? tim_37 : tim_19;
	unsigned mm;

	for (mm = 0; mm < 2; mm++) {
		pc_wr(pc_cci[0], PC_CCI_SCL_CTL(mm), t[0]);
		pc_wr(pc_cci[0], PC_CCI_SDA_CTL_0(mm), t[1]);
		pc_wr(pc_cci[0], PC_CCI_SDA_CTL_1(mm), t[2]);
		pc_wr(pc_cci[0], PC_CCI_SDA_CTL_2(mm), t[3]);
		pc_wr(pc_cci[0], PC_CCI_MISC_CTL(mm), t[4]);
	}
}

/* Stage D driver helpers.
 * w31..w33 proved the CCI0 sensors answer ONLY when every transaction is
 * preceded by pc_cci_reset_engine() + pc_cci_refresh_timing(). That fix
 * lived in the probe blocks; these helpers move it into the normal driver
 * read/write path so a real sensor init table can talk to the parts without
 * re-implementing the reset+timing dance at every call site.
 * CCI core is 37.5 MHz (Android running state; DT clock-rates 37500000). */

/* Generalized register write used by the init-table replay. reg is always a
 * 16-bit address (2 bytes on the bus); data_bytes is 1 (8-bit data) or 2
 * (16-bit data). Every transaction does the per-sensor reset+timing refresh. */
static int
pc_cci_write_reg(vm_offset_t cci, unsigned master, uint8_t slave,
    uint16_t reg, uint16_t val, unsigned data_bytes)
{
	uint32_t cur;
	int ret;

	pc_cci_reset_engine();
	pc_cci_refresh_timing(1);	/* 37.5 MHz, verified talking to sensors */
	pc_wr(cci, PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(cci, PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

	/* Q0: SET_PARAM(select slave) + ONE WRITE word carrying the 2-byte register
	 * address AND the data + REPORT.
	 * SET_PARAM is mandatory: without it the engine has no target address and
	 * every write times out (w35-apply: applied=0 fails=14376 ret=60).
	 *
	 * The v5 reset probe proved the old two-WRITE shape never reached the
	 * sensor: writing 0x0103=1 left PLL 0x0301 at 0x40 and 0x0103 at 0.
	 * mainline i2c-qcom-cci.c `cci_i2c_write()` puts the caller's whole buffer
	 * (register address bytes + data bytes) behind a SINGLE `CCI_I2C_WRITE |
	 * len << 4` word, so the 2+1 and 2+2 cases are one transaction here too.
	 * The old code emitted WRITE(2)/WRITE(1), i.e. two separate transactions:
	 * the data byte was taken as a new register pointer and nothing was
	 * written. This is the central fix; the read path was already correct. */
	pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
	    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave & 0x7fu) << 4);
	if (data_bytes >= 2u) {
		/* 4 data bytes: cmd + 3 bytes in word0, the last byte in word1. */
		pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
		    pc_cci_load_word(PC_CCI_I2C_WRITE | (4u << 4),
		        (uint32_t)(reg >> 8) & 0xffu, (uint32_t)reg & 0xffu,
		        (uint32_t)(val >> 8) & 0xffu));
		pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
		    (uint32_t)val & 0xffu);
	} else {
		pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
		    pc_cci_load_word(PC_CCI_I2C_WRITE | (3u << 4),
		        (uint32_t)(reg >> 8) & 0xffu, (uint32_t)reg & 0xffu,
		        (uint32_t)val & 0xffu));
	}
	pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);

	cur = pc_rd(cci, PC_CCI_Qn_CUR_WORD_CNT(master, 0));
	if (cur == 0 || cur > 32u) {
		printf("PANDORA CAMERA: cci_write M%u queue empty/overflow\n", master);
		return EINVAL;
	}
	pc_wr(cci, PC_CCI_Qn_EXEC_WORD_CNT(master, 0), cur);
	pc_wr(cci, PC_CCI_QUEUE_START, 1u << (master * 2u + 0u));
	ret = pc_cci_wait_irq(cci, 1u << (4u + master * 12u));
	if (ret != 0) {
		printf("PANDORA CAMERA: cci_write M%u IRQ timeout status=%#x\n",
		    master, pc_rd(cci, PC_CCI_IRQ_STATUS_0));
		return ret;
	}
	return 0;
}

/* v32 burst-queue replay: one CCI queue per ~1000-byte payload chunk, matching
 * the vendor camera_io_dev_write segmentation (5x1000B segments; the observed
 * ~24 ms/segment is pure I2C bus time at the tuned clock, not an artificial
 * delay). pc_sensor_apply_tbl's per-register path costs 1.18 ms/write (engine
 * reset + timing + IRQ poll per register) vs the vendor's ~8 us/write — the
 * register stream reached the sensor ~150x slower than Android. The burst
 * queue keeps the vendor's pacing: every register write is one queue word
 * (same packing as pc_cci_write_reg), the whole chunk executes at I2C speed,
 * and one REPORT closes it. Q0 holds 1024 words; 333 entries x (2+1) bytes
 * = 999 payload bytes fits with the command words to spare. */
static int
pc_cci_write_burst(vm_offset_t cci, unsigned master, uint8_t slave,
    const struct pc_init_reg *t, unsigned start, unsigned end, int setup)
{
	uint32_t cur, words = 0;
	int ret;

	if (setup) {
		pc_cci_reset_engine();
		pc_cci_refresh_timing(1);	/* 37.5 MHz, verified talking to sensors */
	}
	pc_wr(cci, PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(cci, PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

	pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
	    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave & 0x7fu) << 4);
	words++;
	for (unsigned i = start; i < end; i++) {
		unsigned db = t[i].width ? t[i].width : 1u;
		if (t[i].reg == 0xffffu) {
			pc_cci_payload_sent++;
		}
		if (db >= 2u) {
			pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
			    pc_cci_load_word(PC_CCI_I2C_WRITE | (4u << 4),
			        (uint32_t)(t[i].reg >> 8) & 0xffu,
			        (uint32_t)t[i].reg & 0xffu,
			        (uint32_t)(t[i].val >> 8) & 0xffu));
			pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
			    (uint32_t)t[i].val & 0xffu);
			words += 2;
		} else {
			pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
			    pc_cci_load_word(PC_CCI_I2C_WRITE | (3u << 4),
			        (uint32_t)(t[i].reg >> 8) & 0xffu,
			        (uint32_t)t[i].reg & 0xffu,
			        (uint32_t)t[i].val & 0xffu));
			words++;
		}
	}
	pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
	words++;

	cur = pc_rd(cci, PC_CCI_Qn_CUR_WORD_CNT(master, 0));
	if (cur == 0 || cur != words) {
		printf("PANDORA CAMERA: cci_burst M%u queue word mismatch "
		    "cur=%u want=%u\n", master, cur, words);
		return EINVAL;
	}
	pc_wr(cci, PC_CCI_Qn_EXEC_WORD_CNT(master, 0), cur);
	pc_wr(cci, PC_CCI_QUEUE_START, 1u << (master * 2u + 0u));
	ret = pc_cci_wait_irq(cci, 1u << (4u + master * 12u));
	if (ret == 0) {
		pc_cci_burst_report++;
		if (pc_cci_last_irq & (1u << (27u + master * 2u)))
			pc_cci_burst_nack++;
	} else {
		pc_cci_burst_timeout++;
	}
	if (ret != 0) {
		printf("PANDORA CAMERA: cci_burst M%u IRQ timeout status=%#x "
		    "cur_cmd=%#x cur_words=%#x report=%#x\n", master,
		    pc_rd(cci, PC_CCI_IRQ_STATUS_0),
		    pc_rd(cci, PC_CCI_I2C_Mm_Qn_CUR_CMD(master, 0)),
		    pc_rd(cci, PC_CCI_Qn_CUR_WORD_CNT(master, 0)),
		    pc_rd(cci, PC_CCI_Qn_REPORT_STATUS(master, 0)));
		return ret;
	}
	return 0;
}

/* Read a 16-bit register over CCI0 master, with the per-transaction
 * reset+timing the sensors require. Stores big-endian value in *out.
 * Mirrors pc_cci_read_reg16 but owns its timing instead of relying on the
 * caller, so it is safe to call from the driver bring-up path. */
static int
pc_cci_read_reg16_timed(vm_offset_t cci, unsigned master, uint8_t slave,
    uint16_t reg, uint16_t *out)
{
	uint32_t rep0 = 1u << (4u + master * 12u);
	uint32_t nack0 = 1u << (27u + master * 2u);
	uint32_t rep1 = 1u << (8u + master * 12u);
	uint32_t nack1 = 1u << (28u + master * 2u);
	uint32_t cur, irq, rd, level;
	unsigned i;
	int attempt;

	/* Mirror the proven w33 chip-id read: per-transaction reset+timing,
	 * poll IRQ for REPORT/NACK, lenient cur (diagnose, never bail), 1-byte read.
	 * The strict cur==0 EINVAL bail was the ret=22 bug after power_up. */
	for (attempt = 0; attempt < 2; attempt++) {
		pc_cci_reset_engine();
		pc_cci_refresh_timing(1);	/* 37.5 MHz, verified talking to sensors */
		pc_wr(cci, PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
		pc_wr(cci, PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

		/* Q0: set 16-bit register address pointer */
		pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
		    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave & 0x7fu) << 4);
		pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
		    pc_cci_load_word(PC_CCI_I2C_WRITE | (2u << 4),
		        (uint32_t)(reg >> 8) & 0xffu, (uint32_t)reg & 0xffu, 0x00u));
		pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 0),
		    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
		cur = pc_rd(cci, PC_CCI_Qn_CUR_WORD_CNT(master, 0));
		printf("PANDORA CAMERA: rdm M%u reg=%#x Q0 cur=%u try=%d\n",
		    master, reg, cur, attempt);
		pc_wr(cci, PC_CCI_Qn_EXEC_WORD_CNT(master, 0), cur);
		pc_wr(cci, PC_CCI_QUEUE_START, 1u << (master * 2u + 0u));
		for (i = 0; i < 100; i++) {
			irq = pc_rd(cci, PC_CCI_IRQ_STATUS_0);
			if (irq & (rep0 | nack0)) break;
			pc_sleep(1);
		}
		if (!(irq & rep0) || (irq & nack0)) {
			printf("PANDORA CAMERA: rdm M%u reg=%#x Q0 irq=%#x retry\n",
			    master, reg, irq);
			continue;
		}

		/* Q1: read 1 byte from current register pointer */
		pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 1),
		    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave & 0x7fu) << 4);
		pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 1),
		    PC_CCI_I2C_READ | (1u << 4));
		pc_wr(cci, PC_CCI_Qn_LOAD_DATA(master, 1),
		    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
		pc_wr(cci, PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
		pc_wr(cci, PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
		cur = pc_rd(cci, PC_CCI_Qn_CUR_WORD_CNT(master, 1));
		pc_wr(cci, PC_CCI_Qn_EXEC_WORD_CNT(master, 1), cur);
		pc_wr(cci, PC_CCI_QUEUE_START, 1u << (master * 2u + 1u));
		for (i = 0; i < 100; i++) {
			irq = pc_rd(cci, PC_CCI_IRQ_STATUS_0);
			if (irq & (rep1 | nack1)) break;
			pc_sleep(1);
		}
		level = pc_rd(cci, PC_CCI_READ_BUF_LEVEL(master));
		rd = level ? pc_rd(cci, PC_CCI_READ_DATA(master)) : 0;
		printf("PANDORA CAMERA: rdm M%u reg=%#x raw=%#x buf=%u\n",
		    master, reg, rd, level);
		pc_wr(cci, PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
		pc_wr(cci, PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
		if (level >= 1) {
			/* byte[1] is the data (status prefix in byte[0]) */
			*out = (uint16_t)((rd >> 8) & 0xffu);
			return 0;
		}
	}
	return EIO;
}

static void
pc_cci_shape_matrix(unsigned m, uint8_t slave, uint16_t reg, int clk37)
{
	unsigned shape;

	for (shape = 0; shape < 4; shape++) {
		unsigned q = (shape & 1u) ? 1u : 0u;
		int locked = (shape & 2u) ? 1 : 0;
		uint32_t rep, nack, irq = 0, words, rst, rd, level;
		unsigned i;

		pc_cci_reset_engine();
		pc_cci_refresh_timing(clk37);
		pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
		pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

		if (locked)
			pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, q), PC_CCI_I2C_LOCK);
		pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, q),
		    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave << 4));
		/* w32: real 16-bit register address. Samsung-family chip-ID is at
		 * 0x0000; OmniVision-family is conventionally at 0x300a. */
		pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, q),
		    pc_cci_load_word(PC_CCI_I2C_WRITE | (2u << 4),
		        ((uint32_t)reg >> 8) & 0xffu, (uint32_t)reg & 0xffu, 0x00u));
		pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, q),
		    PC_CCI_I2C_READ | (2u << 4));
		pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, q),
		    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
		if (locked)
			pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, q), PC_CCI_I2C_UNLOCK);

		words = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, q));
		pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, q), words);
		pc_wr(pc_cci[0], PC_CCI_QUEUE_START, 1u << (m * 2u + q));

		/* Q0: M0 BIT(4)/M1 BIT(16); Q1: M0 BIT(8)/M1 BIT(20).
		 * NACK: M0_Q0 BIT(27), M0_Q1 BIT(28), M1_Q0 BIT(29), M1_Q1 BIT(30). */
		rep  = 1u << (4u + m * 12u + q * 4u);
		nack = 1u << (27u + m * 2u + q);
		for (i = 0; i < 100; i++) {
			irq = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
			if (irq & (rep | nack))
				break;
			pc_sleep(1);
		}
		rst = pc_rd(pc_cci[0], PC_CCI_Qn_REPORT_STATUS(m, q));
		level = pc_rd(pc_cci[0], PC_CCI_READ_BUF_LEVEL(m));
		rd = level ? pc_rd(pc_cci[0], PC_CCI_READ_DATA(m)) : 0;
		printf("PANDORA CAMERA: w32 S%u M%u Q%u lock=%d addr=%#x reg=%#x "
		    "words=%u polls=%u irq=%#x report=%#x buf=%u data=%#x -> %s\n",
		    shape, m, q, locked, slave, reg, words, i, irq, rst, level, rd,
		    (irq & nack) ? "NACK" : ((irq & rep) ? "DONE_NO_NACK" : "TIMEOUT"));
		pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
		pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	}
	pc_cci_reset_engine();
}

/* Pure 1-byte WRITE address probe. No READ, so it cannot be polluted by
 * the READ-stage NACK. Returns 1 if the queue completed without a NACK. */
static unsigned
pc_cci_write_probe(unsigned m, uint8_t slave)
{
	uint32_t irq = 0, exec;
	uint32_t rep = 1u << (4u + m * 12u);   /* Q0 REPORT: M1 = BIT(16) */
	uint32_t nack = 1u << (27u + m * 2u);  /* Q0 NACK:   M1 = BIT(29) */
	unsigned i;

	pc_cci_reset_engine();
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave << 4));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    pc_cci_load_word(PC_CCI_I2C_WRITE | (1u << 4), 0x00u, 0x00u, 0x00u));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
	exec = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 0));
	pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 0), exec);
	pc_wr(pc_cci[0], PC_CCI_QUEUE_START, 1u << (m * 2u));
	for (i = 0; i < 60; i++) {
		irq = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
		if (irq & (rep | nack))
			break;
		pc_sleep(1);
	}
	/* A TIMEOUT also has irq=0, so "no NACK bit" is NOT sufficient.
	 * Only a real Q0 REPORT with no NACK counts as an ACK. */
	if (irq & nack)
		return 0u;
	if (irq & rep) {
		printf("PANDORA CAMERA: w27 WRITE-PROBE M%u addr=%#x -> ACK "
		    "exec=%u polls=%u irq=%#x\n", m, slave, exec, i, irq);
		return 1u;
	}
	printf("PANDORA CAMERA: w27 WRITE-PROBE M%u addr=%#x -> TIMEOUT "
	    "exec=%u polls=%u irq=%#x\n", m, slave, exec, i, irq);
	return 0u;
}

static void
pc_cci_txn_ab(unsigned m, uint8_t slave)
{
	uint32_t irq, exec, rep_q0, nack_q0, rep_q1, nack_q1;
	unsigned i;

	rep_q0  = 1u << (4u + m * 12u);   /* M1_Q0_REPORT = BIT(16) */
	nack_q0 = 1u << (27u + m * 2u);   /* M1_Q0_NACK   = BIT(29) */
	rep_q1  = rep_q0 << 4u;            /* M1_Q1_REPORT = BIT(20) */
	nack_q1 = nack_q0 << 1u;           /* M1_Q1_NACK   = BIT(30) */

	/* A: minimal 1-byte WRITE on Q0 (identical to w25 pad trace) */
	pc_cci_reset_engine();
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave << 4));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    pc_cci_load_word(PC_CCI_I2C_WRITE | (1u << 4), 0x00u, 0x00u, 0x00u));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
	exec = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 0));
	pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 0), exec);
	pc_wr(pc_cci[0], PC_CCI_QUEUE_START, 1u << (m * 2u));
	for (i = 0; i < 200; i++) {
		irq = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
		if (irq & (rep_q0 | nack_q0))
			break;
		pc_sleep(1);
	}
	printf("PANDORA CAMERA: w26 TXN-A min-WRITE1B M%u addr=%#x exec=%u "
	    "polls=%u irq=%#x -> %s\n", m, slave, exec, i, irq,
	    (irq & nack_q0) ? "NACK" :
	    ((irq & rep_q0) ? "DONE_NO_NACK" : "TIMEOUT"));

	/* B: upstream cci_i2c_read() shape - SET_PARAM + READ + REPORT on Q1 */
	pc_cci_reset_engine();
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 1),
	    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave << 4));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 1),
	    PC_CCI_I2C_READ | (2u << 4));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 1),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
	exec = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 1));
	pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 1), exec);
	pc_wr(pc_cci[0], PC_CCI_QUEUE_START, 1u << (m * 2u + 1u));
	for (i = 0; i < 200; i++) {
		irq = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
		if (irq & (rep_q1 | nack_q1))
			break;
		pc_sleep(1);
	}
	printf("PANDORA CAMERA: w26 TXN-B upstream-READ2B M%u addr=%#x exec=%u "
	    "polls=%u irq=%#x data=%#x -> %s\n", m, slave, exec, i, irq,
	    pc_rd(pc_cci[0], PC_CCI_READ_DATA(m)),
	    (irq & nack_q1) ? "NACK" :
	    ((irq & rep_q1) ? "DONE_NO_NACK" : "TIMEOUT"));
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
}

/* C-2b-w9: sensor power-up + chip-ID (Path A continuation). */
/*
 * C-2b-w11: CCI queue diagnostic. Verifies register writes take effect and
 * tests minimal vs full queues. No power-up, no sensor writes.
 */
static void
pc_w11_queue_diag(void)
{
	uint32_t v, cur, exec_cnt, qs_val;
	unsigned m = 1;

	if (pc_cci[0] == 0) {
		printf("PANDORA CAMERA: w11 CCI not mapped, skip\n");
		return;
	}

	pc_wr(pc_camcc, PC_CCI0_CBCR, pc_rd(pc_camcc, PC_CCI0_CBCR) | PC_CBCR_ENABLE);
	if (pc_wait_branch_on("w11", PC_CCI0_CBCR) != 0) {
		printf("PANDORA CAMERA: w11 branch did NOT come up; abort\n");
		return;
	}

	pc_wr(pc_cci[0], PC_CCI_RESET_CMD, PC_CCI_RESET_CMD_MASK);
	{
		uint32_t rst_st = 0;
		for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
			rst_st = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
			if (rst_st & PC_BIT(24))
				break;
			pc_sleep(1);
		}
		printf("PANDORA CAMERA: w11 CCI reset done (status=%#x)\n", rst_st);
		pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, rst_st);
		pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	}

	{
		static const uint32_t timings[][5] = {
			{ 78u << 16 | 114u, 28u << 16 | 28u, 10u << 16 | 77u, 118u, 0x161u },
		};
		for (unsigned mm = 0; mm < 2; mm++) {
			pc_wr(pc_cci[0], PC_CCI_SCL_CTL(mm), timings[0][0]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_0(mm), timings[0][1]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_1(mm), timings[0][2]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_2(mm), timings[0][3]);
			pc_wr(pc_cci[0], PC_CCI_MISC_CTL(mm), timings[0][4]);
		}
	}
	pc_wr(pc_cci[0], PC_CCI_IRQ_MASK_0,
	    0x1u | 0x10u | 0x100u | 0x1000u | 0x10000u | 0x100000u
	    | PC_BIT(24) | 0x18000ee6u | 0x60ee6000u);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

	printf("PANDORA CAMERA: w11 DIAG timing: SCL=%#x SDA0=%#x MISC=%#x\n",
	    pc_rd(pc_cci[0], PC_CCI_SCL_CTL(m)),
	    pc_rd(pc_cci[0], PC_CCI_SDA_CTL_0(m)),
	    pc_rd(pc_cci[0], PC_CCI_MISC_CTL(m)));

	/* --- Test A: minimal REPORT-only --- */
	printf("PANDORA CAMERA: w11 TEST A: REPORT-only on M%u\n", m);
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);

	cur = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 0));
	printf("PANDORA CAMERA: w11 A cur_word_cnt=%u (expect 1)\n", cur);
	printf("PANDORA CAMERA: w11 A cur_cmd=%#x\n",
	    pc_rd(pc_cci[0], PC_CCI_Qn_CUR_CMD(m, 0)));

	pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 0), cur);
	exec_cnt = pc_rd(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 0));
	printf("PANDORA CAMERA: w11 A exec_word_cnt readback=%u\n", exec_cnt);

	qs_val = 1u << (m * 2u + 0u);
	pc_wr(pc_cci[0], PC_CCI_QUEUE_START, qs_val);
	printf("PANDORA CAMERA: w11 A QUEUE_START w=%#x rb=%#x\n",
	    qs_val, pc_rd(pc_cci[0], PC_CCI_QUEUE_START));

	v = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
	printf("PANDORA CAMERA: w11 A IRQ now=%#x\n", v);
	pc_sleep(2);
	v = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
	printf("PANDORA CAMERA: w11 A IRQ +2ms=%#x cur_cmd=%#x\n",
	    v, pc_rd(pc_cci[0], PC_CCI_Qn_CUR_CMD(m, 0)));

	{
		int ret = pc_cci_wait_irq(pc_cci[0], 1u << (4u + m * 12u));
		printf("PANDORA CAMERA: w11 A wait_irq ret=%d\n", ret);
		if (ret == 0)
			printf("PANDORA CAMERA: w11 A report_status=%#x\n",
			    pc_rd(pc_cci[0], PC_CCI_Qn_REPORT_STATUS(m, 0)));
	}

	/* Reset between tests */
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	pc_wr(pc_cci[0], PC_CCI_RESET_CMD, PC_CCI_RESET_CMD_MASK);
	pc_sleep(1);

	/* --- Test B: SET_PARAM+WRITE+REPORT --- */
	printf("PANDORA CAMERA: w11 TEST B: SET_PARAM+WRITE+REPORT on M%u\n", m);
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_SET_PARAM | (0x20u << 4));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    pc_cci_load_word(PC_CCI_I2C_WRITE | (2u << 4), 0x00u, 0x00u, 0x00u));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);

	cur = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 0));
	printf("PANDORA CAMERA: w11 B cur_word_cnt=%u (expect 3)\n", cur);
	printf("PANDORA CAMERA: w11 B cur_cmd=%#x\n",
	    pc_rd(pc_cci[0], PC_CCI_Qn_CUR_CMD(m, 0)));

	pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 0), cur);
	qs_val = 1u << (m * 2u + 0u);
	pc_wr(pc_cci[0], PC_CCI_QUEUE_START, qs_val);
	printf("PANDORA CAMERA: w11 B QUEUE_START w=%#x rb=%#x\n",
	    qs_val, pc_rd(pc_cci[0], PC_CCI_QUEUE_START));

	v = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
	printf("PANDORA CAMERA: w11 B IRQ now=%#x\n", v);
	pc_sleep(2);
	v = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
	printf("PANDORA CAMERA: w11 B IRQ +2ms=%#x cur_cmd=%#x\n",
	    v, pc_rd(pc_cci[0], PC_CCI_Qn_CUR_CMD(m, 0)));

	{
		int ret = pc_cci_wait_irq(pc_cci[0], 1u << (4u + m * 12u));
		printf("PANDORA CAMERA: w11 B wait_irq ret=%d\n", ret);
		if (ret == 0)
			printf("PANDORA CAMERA: w11 B report_status=%#x\n",
			    pc_rd(pc_cci[0], PC_CCI_Qn_REPORT_STATUS(m, 0)));
	}

	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	pc_wr(pc_camcc, PC_CCI0_CBCR, pc_rd(pc_camcc, PC_CCI0_CBCR) & ~PC_CBCR_ENABLE);
	printf("PANDORA CAMERA: C-2b-w11 result: queue diag done\n");
}

/*
 * C-2b-w12: powered CCI queue diagnostic. Power up the sensor first (w9
 * sequence), then run w11-style queue tests. Also reads I2C SDA/SCL GPIO
 * pin states before and during the transaction.
 */
static void
pc_w12_powered_diag(void)
{
	uint32_t v, cur, qs_val;
	unsigned m = 1;

	if (pc_cci[0] == 0) {
		printf("PANDORA CAMERA: w12 CCI not mapped, skip\n");
		return;
	}

	/* CCI0 branch on */
	pc_wr(pc_camcc, PC_CCI0_CBCR, pc_rd(pc_camcc, PC_CCI0_CBCR) | PC_CBCR_ENABLE);
	if (pc_wait_branch_on("w12", PC_CCI0_CBCR) != 0) {
		printf("PANDORA CAMERA: w12 branch did NOT come up; abort\n");
		return;
	}

	/* CCI reset + clear */
	pc_wr(pc_cci[0], PC_CCI_RESET_CMD, PC_CCI_RESET_CMD_MASK);
	{
		uint32_t rst_st = 0;
		for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
			rst_st = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
			if (rst_st & PC_BIT(24))
				break;
			pc_sleep(1);
		}
		printf("PANDORA CAMERA: w12 CCI reset done (status=%#x)\n", rst_st);
		pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, rst_st);
		pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	}

	/* Timing */
	{
		static const uint32_t timings[][5] = {
			{ 78u << 16 | 114u, 28u << 16 | 28u, 10u << 16 | 77u, 118u, 0x161u },
		};
		for (unsigned mm = 0; mm < 2; mm++) {
			pc_wr(pc_cci[0], PC_CCI_SCL_CTL(mm), timings[0][0]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_0(mm), timings[0][1]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_1(mm), timings[0][2]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_2(mm), timings[0][3]);
			pc_wr(pc_cci[0], PC_CCI_MISC_CTL(mm), timings[0][4]);
		}
	}
	pc_wr(pc_cci[0], PC_CCI_IRQ_MASK_0,
	    0x1u | 0x10u | 0x100u | 0x1000u | 0x10000u | 0x100000u
	    | PC_BIT(24) | 0x18000ee6u | 0x60ee6000u);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

	/* Power up wide sensor (same as w9) */
	printf("PANDORA CAMERA: w12 RPMh: L5M_E1 1800mV, B1B_E0 3400mV, B2B_E0 2704mV\n");
	pandora_rpmh_resource("L5M_E1", 0, 1800);
	pandora_rpmh_resource("L5M_E1", 4, 1);
	pandora_rpmh_resource("B1B_E0", 0, 3400);
	pandora_rpmh_resource("B1B_E0", 4, 1);
	pandora_rpmh_resource("B2B_E0", 0, 2704);
	pandora_rpmh_resource("B2B_E0", 4, 1);
	pc_sleep(1);

	printf("PANDORA CAMERA: w12 GPIO: 107=high (wide pwr), 116=high (afvdd)\n");
	pc_gpio_set(107, 0, 0, 2, 1);
	pc_gpio_set(116, 0, 0, 2, 1);
	pc_sleep(1);

	printf("PANDORA CAMERA: w12 GPIO 106=low (reset assert)\n");
	pc_gpio_set(106, 0, 0, 2, 0);
	pc_sleep(10);

	printf("PANDORA CAMERA: w12 GPIO 89=cam_mclk (func=1, 8mA)\n");
	pc_gpio_set(89, 1, 0, 8, -1);
	pc_sleep(5);

	/* Read I2C SDA/SCL pin state via TLMM GPIO config+in */
	/* CCI0 I2C pins: SDA=gpio5, SCL=gpio4 (from vendor DT) */
	printf("PANDORA CAMERA: w12 I2C pin state (before xfer):\n");
	printf("PANDORA CAMERA: w12   gpio5 SDA cfg=%#x in=%#x\n",
	    pc_rd(pc_tlmm, 0x0005u * 0x1000u), pc_rd(pc_tlmm, 0x0005u * 0x1000u + 0x004u));
	printf("PANDORA CAMERA: w12   gpio4 SCL cfg=%#x in=%#x\n",
	    pc_rd(pc_tlmm, 0x0004u * 0x1000u), pc_rd(pc_tlmm, 0x0004u * 0x1000u + 0x004u));

	/* Test A: REPORT-only (verify engine works with power) */
	printf("PANDORA CAMERA: w12 TEST A: REPORT-only on M%u (powered)\n", m);
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
	cur = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 0));
	printf("PANDORA CAMERA: w12 A cur_word_cnt=%u\n", cur);

	pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 0), cur);
	qs_val = 1u << (m * 2u + 0u);
	pc_wr(pc_cci[0], PC_CCI_QUEUE_START, qs_val);
	v = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
	printf("PANDORA CAMERA: w12 A IRQ now=%#x\n", v);
	{
		int ret = pc_cci_wait_irq(pc_cci[0], 1u << (4u + m * 12u));
		printf("PANDORA CAMERA: w12 A wait_irq ret=%d\n", ret);
	}

	/* Reset between tests */
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	pc_wr(pc_cci[0], PC_CCI_RESET_CMD, PC_CCI_RESET_CMD_MASK);
	pc_sleep(1);

	/* Test B: full SET_PARAM+WRITE+REPORT (powered) */
	printf("PANDORA CAMERA: w12 TEST B: SET_PARAM+WRITE+REPORT on M%u (powered)\n", m);
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_SET_PARAM | (0x20u << 4));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    pc_cci_load_word(PC_CCI_I2C_WRITE | (2u << 4), 0x00u, 0x00u, 0x00u));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);

	cur = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 0));
	printf("PANDORA CAMERA: w12 B cur_word_cnt=%u\n", cur);

	pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 0), cur);
	qs_val = 1u << (m * 2u + 0u);
	pc_wr(pc_cci[0], PC_CCI_QUEUE_START, qs_val);

	v = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
	printf("PANDORA CAMERA: w12 B IRQ now=%#x\n", v);
	pc_sleep(2);
	v = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
	printf("PANDORA CAMERA: w12 B IRQ +2ms=%#x cur_cmd=%#x\n",
	    v, pc_rd(pc_cci[0], PC_CCI_Qn_CUR_CMD(m, 0)));

	/* Read I2C pins during transfer */
	printf("PANDORA CAMERA: w12 I2C pin state (during xfer):\n");
	printf("PANDORA CAMERA: w12   gpio5 SDA in=%#x\n",
	    pc_rd(pc_tlmm, 0x0005u * 0x1000u + 0x004u));
	printf("PANDORA CAMERA: w12   gpio4 SCL in=%#x\n",
	    pc_rd(pc_tlmm, 0x0004u * 0x1000u + 0x004u));

	{
		int ret = pc_cci_wait_irq(pc_cci[0], 1u << (4u + m * 12u));
		printf("PANDORA CAMERA: w12 B wait_irq ret=%d status=%#x\n",
		    ret, pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0));
		if (ret == 0)
			printf("PANDORA CAMERA: w12 B report_status=%#x\n",
			    pc_rd(pc_cci[0], PC_CCI_Qn_REPORT_STATUS(m, 0)));
	}

	/* Rollback */
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	printf("PANDORA CAMERA: w12 rollback: MCLK off -> reset high -> GPIO off -> RPMh off\n");
	pc_gpio_set(89, 0, 0, 2, -1);
	pc_gpio_set(106, 0, 0, 2, 1);
	pc_gpio_set(107, 0, 0, 2, 0);
	pc_gpio_set(116, 0, 0, 2, 0);
	pandora_rpmh_resource("L5M_E1", 4, 0);
	pandora_rpmh_resource("B1B_E0", 4, 0);
	pandora_rpmh_resource("B2B_E0", 4, 0);
	pc_wr(pc_camcc, PC_CCI0_CBCR, pc_rd(pc_camcc, PC_CCI0_CBCR) & ~PC_CBCR_ENABLE);
	printf("PANDORA CAMERA: C-2b-w12 result: powered diag done\n");
}

/*
 * C-2b-w13: pinmux fix + powered I2C chip-ID probe.
 * w12 proved: engine works (REPORT-only IRQ ok), power works, but WRITE hangs
 * because CCI I2C pins (gpio 109-112) are in GPIO mode (func=0), not CCI I2C.
 * w13 configures the pins to CCI I2C function, then runs chip-ID reads.
 */
static void
pc_w13_pinnmux_i2c(void)
{
	uint32_t v, cur, ctl;
	unsigned m = 1; /* CCI0 M1 = wide, slave 0x20 */
	int clk37 = 0;  /* set by pc_cci_clk_37mhz(); selects the timing table */
	static const uint8_t cci0_m0[] = {109, 110}; /* SDA, SCL */
	static const uint8_t cci0_m1[] = {111, 112}; /* SDA, SCL */

	if (pc_cci[0] == 0 || pc_tlmm == 0) {
		printf("PANDORA CAMERA: w13 CCI/TLMM not mapped, skip\n");
		return;
	}

	/* 1. CCI0 branch on */
	pc_wr(pc_camcc, PC_CCI0_CBCR, pc_rd(pc_camcc, PC_CCI0_CBCR) | PC_CBCR_ENABLE);
	if (pc_wait_branch_on("w13", PC_CCI0_CBCR) != 0) {
		printf("PANDORA CAMERA: w13 branch did NOT come up; abort\n");
		return;
	}

	/* 2. CCI reset */
	pc_wr(pc_cci[0], PC_CCI_RESET_CMD, PC_CCI_RESET_CMD_MASK);
	{
		uint32_t rst_st = 0;
		for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
			rst_st = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
			if (rst_st & PC_BIT(24))
				break;
			pc_sleep(1);
		}
		printf("PANDORA CAMERA: w13 CCI reset done (status=%#x)\n", rst_st);
		pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, rst_st);
		pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	}

	/* 3. Power up sensor - w30: 1:1 mirror of the Android
	 * cam_sensor_power_up() sequence measured on THIS device with tracefs
	 * (docs/CAMERA_C2B_ANDROID_POWER_SEQUENCE.md).
	 *
	 * Android order: assert resets + park MCLK pins as input -> B2B_E0
	 *   -> afvdd(116) -> VIO(L5M_E1) -> tele(113 + L3N/L5N)
	 *   -> MCLK 19.2MHz from XO -> wide(107) -> wide reset release
	 *   -> tele reset release -> CCI0 37.5MHz -> settle -> I2C.
	 * Each rail is separated by ~1 ms. MCLK is XO/19.2 MHz with
	 * CFG_RCGR=0x00100001 / CBCR=0x08000001; Android never enables a
	 * BDISTM PLL0 (w21..w29 wrongly used 960 MHz / 24 MHz).
	 */
	{
		/* step0: Android drives gpio89/92 as INPUT (OE=0, func=cam_mclk,
		 * 2 mA, bias-disable) and asserts BOTH resets BEFORE any rail.
		 * w21..w29 drove them as GPIO outputs (OE=1, 8 mA), which can
		 * override the clock controller's MCLK output entirely. */
		/* out=-1 is required: pc_gpio_set() sets CTL OE bit (0x200) for ANY
		 * out >= 0, including 0. Only -1 leaves OE=0 (input direction). */
		pc_gpio_set(89, 1, 0, 2, -1);
		pc_gpio_set(92, 1, 0, 2, -1);
		pc_gpio_set(106, 0, 0, 2, 0);  /* wide reset assert (low) */
		pc_gpio_set(105, 0, 0, 2, 0);  /* tele reset assert (low) */
		printf("PANDORA CAMERA: w30 step0 reset-first: 89ctl=%#x 92ctl=%#x "
		    "106ctl=%#x 105ctl=%#x\n",
		    pc_rd(pc_tlmm, PC_GPIO(89)), pc_rd(pc_tlmm, PC_GPIO(92)),
		    pc_rd(pc_tlmm, PC_GPIO(106)), pc_rd(pc_tlmm, PC_GPIO(105)));
		pc_sleep(1);

		/* step1: B2B_E0 (bob2) 2704 mV - first rail in Android trace.
		 * B1B_E0 3400 mV is kept from w22 (already verified healthy). */
		{
			int a = pandora_rpmh_resource("B1B_E0", 0, 3400);
			int b = pandora_rpmh_resource("B1B_E0", 4, 1);
			int c = pandora_rpmh_resource("B2B_E0", 0, 2704);
			int d = pandora_rpmh_resource("B2B_E0", 4, 1);
			printf("PANDORA CAMERA: w30 step1 B1B(%d,%d) B2B(%d,%d)\n",
			    a, b, c, d);
		}
		/* w28/w29 MODE vote kept verbatim (w29 healthy). */
		{
			int m1 = pandora_rpmh_resource("L5M_E1", 8, 7);
			int m2 = pandora_rpmh_resource("B1B_E0", 8, 7);
			int m3 = pandora_rpmh_resource("B2B_E0", 8, 7);
			printf("PANDORA CAMERA: w30 step1 MODE ret: L5M=%d B1B=%d B2B=%d\n",
			    m1, m2, m3);
		}
		pc_sleep(1);

		/* step2: wide afvdd gpio116 */
		pc_gpio_set(116, 0, 0, 2, 1);
		printf("PANDORA CAMERA: w30 step2 afvdd gpio116 ctl=%#x in=%#x\n",
		    pc_rd(pc_tlmm, PC_GPIO(116)), pc_rd(pc_tlmm, PC_GPIO(116) + 0x4));
		pc_sleep(1);

		/* step3: VIO L5M_E1 1800 mV */
		{
			int a = pandora_rpmh_resource("L5M_E1", 0, 1800);
			int b = pandora_rpmh_resource("L5M_E1", 4, 1);
			printf("PANDORA CAMERA: w30 step3 VIO L5M_E1 1800mV ret(%d,%d)\n", a, b);
		}
		pc_sleep(1);

		/* step4: tele rails + gpio113 (Android enables n_l3/n_l5 here) */
		{
			int a = pandora_rpmh_resource("L3N_E1", 0, 1800);
			int b = pandora_rpmh_resource("L3N_E1", 4, 1);
			int c = pandora_rpmh_resource("L5N_E1", 0, 3300);
			int d = pandora_rpmh_resource("L5N_E1", 4, 1);
			printf("PANDORA CAMERA: w30 step4 tele RPMh L3N(%d,%d) L5N(%d,%d)\n",
			    a, b, c, d);
		}
		pc_gpio_set(113, 0, 0, 2, 1);
		printf("PANDORA CAMERA: w30 step4 tele vana/vdig gpio113 ctl=%#x\n",
		    pc_rd(pc_tlmm, PC_GPIO(113)));
		pc_sleep(1);

		/* step5: MCLK - copy the Android running register values.
		 * CFG_RCGR=0x00100001 = SRC_SEL 0 (bi_tcxo/XO), SRC_DIV 1,
		 * HW_CLK_CTRL; CBCR BIT(0) only (upper bits are read-only).
		 * Offsets from pc_clock_probe(): cmd 4000/4038/4054/4070,
		 * cbcr 4018/4050/406c/4088. w21's 0x401c was NOT a cmd_rcgr. */
		{
			static const uint32_t mclk_cmd[] = { 0x4000u, 0x4038u, 0x4054u, 0x4070u };
			static const uint32_t mclk_cbcr[] = { 0x4018u, 0x4050u, 0x406cu, 0x4088u };
			for (unsigned mi = 0; mi < 4; mi++) {
				uint32_t cmd = mclk_cmd[mi];
				uint32_t cbcr = mclk_cbcr[mi];
				printf("PANDORA CAMERA: w30 step5 mclk%u BEFORE cfg=%#x cmd=%#x cbcr=%#x\n",
				    mi, pc_rd(pc_bdistm, cmd + 4), pc_rd(pc_bdistm, cmd),
				    pc_rd(pc_bdistm, cbcr));
				pc_wr(pc_bdistm, cmd + 4, 0x00100001u);
				/* shared RCG: clear CMD_ROOT_OFF(bit31), then UPDATE(bit0).
				 * Android running state reads CMD_RCGR=0, so do NOT leave
				 * ROOT_EN(bit1) set like w21's 0x3 did. */
				pc_wr(pc_bdistm, cmd, (pc_rd(pc_bdistm, cmd) & ~0x80000000u) | 0x1u);
				for (unsigned pi = 0; pi < 50; pi++) {
					if (!(pc_rd(pc_bdistm, cmd) & 0x1u))
						break;
					pc_sleep(1);
				}
				pc_wr(pc_bdistm, cbcr, pc_rd(pc_bdistm, cbcr) | 0x1u);
				printf("PANDORA CAMERA: w30 step5 mclk%u AFTER cfg=%#x cmd=%#x "
				    "cbcr=%#x target cfg=0x100001 cbcr=0x8000001\n",
				    mi, pc_rd(pc_bdistm, cmd + 4), pc_rd(pc_bdistm, cmd),
				    pc_rd(pc_bdistm, cbcr));
			}
		}
		pc_sleep(1);

		/* step6: wide avdd/dvdd/avdd1 gpio107 */
		pc_gpio_set(107, 0, 0, 2, 1);
		printf("PANDORA CAMERA: w30 step6 wide pwr gpio107 ctl=%#x in=%#x\n",
		    pc_rd(pc_tlmm, PC_GPIO(107)), pc_rd(pc_tlmm, PC_GPIO(107) + 0x4));
		pc_sleep(1);

		/* step7: wide reset RELEASE (Android holds assert ~17 ms) */
		pc_gpio_set(106, 0, 0, 2, 1);
		printf("PANDORA CAMERA: w30 step7 wide reset 106 RELEASE\n");
		pc_sleep(18);

		/* step8: tele reset RELEASE */
		pc_gpio_set(105, 0, 0, 2, 1);
		printf("PANDORA CAMERA: w30 step8 tele reset 105 RELEASE\n");
		pc_sleep(3);
	}

	/* w29: align CCI core clock AND the I2C timing with the working
	 * Android configuration (both must match or SCL/tsu/thd go wrong).
	 * w30: now runs AFTER the sensor reset releases, matching Android
	 * where cam_cc_cci_0_clk is enabled LAST, just before the first I2C. */
	clk37 = pc_cci_clk_37mhz();

	/* 4. PINMUX FIX: configure CCI0 I2C pins to CCI I2C function */
	/* TLMM layout: bits[1:0]=pull, bits[5:2]=func, bits[7:6]=drv, bit[9]=oe */
	/* CCI I2C function = 1 (cci_i2c_sdaN/sclN) */
	printf("PANDORA CAMERA: w13 PINMUX: configuring CCI0 I2C pins\n");
	for (unsigned i = 0; i < 2; i++) {
		/* M0 pins */
		ctl = pc_rd(pc_tlmm, PC_GPIO(cci0_m0[i]));
		printf("PANDORA CAMERA: w13   gpio%u BEFORE ctl=%#x\n", cci0_m0[i], ctl);
		/* w28: DT nezha_cci_*_active/config = bias-disable + 2mA. */
		ctl = (ctl & ~0x3ffu) | (1u << 2);
		pc_wr(pc_tlmm, PC_GPIO(cci0_m0[i]), ctl);
		printf("PANDORA CAMERA: w13   gpio%u AFTER  ctl=%#x\n", cci0_m0[i],
		    pc_rd(pc_tlmm, PC_GPIO(cci0_m0[i])));

		/* M1 pins */
		ctl = pc_rd(pc_tlmm, PC_GPIO(cci0_m1[i]));
		printf("PANDORA CAMERA: w13   gpio%u BEFORE ctl=%#x\n", cci0_m1[i], ctl);
		ctl = (ctl & ~0x3ffu) | (1u << 2);
		pc_wr(pc_tlmm, PC_GPIO(cci0_m1[i]), ctl);
		printf("PANDORA CAMERA: w13   gpio%u AFTER  ctl=%#x\n", cci0_m1[i],
		    pc_rd(pc_tlmm, PC_GPIO(cci0_m1[i])));
	}

	/* 5. CCI timing: MUST match the core clock actually running.
	 * Upstream hw_params[19.2MHz][STD] vs hw_params[37.5MHz][STD].
	 * DT has no clock-frequency property -> I2C_MODE_STANDARD. */
	{
		static const uint32_t tim_19m[][5] = {
			{ 78u << 16 | 114u, 28u << 16 | 28u, 10u << 16 | 77u, 118u, 0x161u },
		};
		static const uint32_t tim_37m[][5] = {
			{ 201u << 16 | 174u, 204u << 16 | 231u, 22u << 16 | 162u, 227u, 0x163u },
		};
		const uint32_t (*t)[5] = clk37 ? tim_37m : tim_19m;
		for (unsigned mm = 0; mm < 2; mm++) {
			pc_wr(pc_cci[0], PC_CCI_SCL_CTL(mm), t[0][0]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_0(mm), t[0][1]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_1(mm), t[0][2]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_2(mm), t[0][3]);
			pc_wr(pc_cci[0], PC_CCI_MISC_CTL(mm), t[0][4]);
		}
		printf("PANDORA CAMERA: w28c timing %s: scl=%#x sda0=%#x sda1=%#x "
		    "sda2=%#x misc=%#x\n",
		    clk37 ? "37.5MHz STD" : "19.2MHz STD",
		    t[0][0], t[0][1], t[0][2], t[0][3], t[0][4]);
	}
	pc_wr(pc_cci[0], PC_CCI_IRQ_MASK_0,
	    0x1u | 0x10u | 0x100u | 0x1000u | 0x10000u | 0x100000u
	    | PC_BIT(24) | 0x18000ee6u | 0x60ee6000u);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

	/* 6. Pin state after mux */
	printf("PANDORA CAMERA: w13 I2C pin state after mux:\n");
	printf("PANDORA CAMERA: w13   gpio111 SDA ctl=%#x in=%#x\n",
	    pc_rd(pc_tlmm, PC_GPIO(111)), pc_rd(pc_tlmm, PC_GPIO(111) + 4));
	printf("PANDORA CAMERA: w13   gpio112 SCL ctl=%#x in=%#x\n",
	    pc_rd(pc_tlmm, PC_GPIO(112)), pc_rd(pc_tlmm, PC_GPIO(112) + 4));

	/* 7. Multi-address I2C scan on M1 (wide) */
	/* w25: trace the pads while CCI runs one transaction, before the scan.
	 * pinmux is func=1 (CCI) and CCI0 branch is on at this point. */
	pc_cci_pad_trace(m, 0x10u); /* 0x10 = a w23/w24 bit-bang ACK address */
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	pc_wr(pc_cci[0], PC_CCI_RESET_CMD, PC_CCI_RESET_CMD_MASK);
	pc_sleep(2);
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

	printf("PANDORA CAMERA: w13 extra settle delay 100ms\n");

	pc_sleep(100);

	/* w31: discriminate the CCI queue shape BEFORE the legacy sweep.
	 * Both pairs use the Android-confirmed 7-bit sid; the 8-bit forms are
	 * still covered by the scan loop below as controls. */
	pc_cci_shape_matrix(1u, 0x10u, 0x300au, clk37); /* wide M1, OV chip-ID 0x5058 */
	pc_cci_shape_matrix(0u, 0x2du, 0x0000u, clk37); /* tele M0, chip-ID 0x1b7e */
	/* NEGATIVE CONTROLS: addresses with no device on either master.
	 * If these return the SAME data as 0x10/0x2d, the w31 "read data" was
	 * CCI FIFO residue and the whole conclusion must be withdrawn. */
	pc_cci_shape_matrix(1u, 0x08u, 0x300au, clk37); /* no device on M1 */
	pc_cci_shape_matrix(0u, 0x77u, 0x0000u, clk37); /* no device on M0 */
	/* w33: clean single-byte ID read to nail the exact chip-ID bytes.
	 * w32 negative controls proved the sensor responds; here we read the ID
	 * registers ONE BYTE AT A TIME (separate Q0 address-write + Q1 data-read
	 * transactions) and dump the raw 32-bit READ_DATA so the byte layout
	 * (status prefix vs payload) is unambiguous. CCI0 core is always 37.5MHz. */
	{
		struct { unsigned m; uint8_t slave; const char *name; uint16_t regs[2]; } devs[] = {
			{ 1u, 0x10u, "wide", { 0x300au, 0x300bu } },
			{ 0u, 0x2du, "tele", { 0x0000u, 0x0001u } },
		};
		for (unsigned d = 0; d < 2; d++) {
			unsigned m = devs[d].m;
			uint8_t slave = devs[d].slave;
			uint32_t rep0  = 1u << (4u  + m * 12u);   /* Q0 REPORT */
			uint32_t nack0 = 1u << (27u + m * 2u);    /* Q0 NACK  */
			uint32_t rep1  = 1u << (8u  + m * 12u);   /* Q1 REPORT */
			uint32_t nack1 = 1u << (28u + m * 2u);    /* Q1 NACK  */
			for (unsigned b = 0; b < 2; b++) {
				uint16_t reg = devs[d].regs[b];
				uint32_t cur, irq, rd, level;
				unsigned i;
				pc_cci_reset_engine();
				pc_cci_refresh_timing(1);
				pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
				pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
				/* Q0: set 16-bit register address pointer */
				pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
				    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave << 4));
				pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
				    pc_cci_load_word(PC_CCI_I2C_WRITE | (2u << 4),
				        ((uint32_t)reg >> 8) & 0xffu,
				        (uint32_t)reg & 0xffu, 0x00u));
				pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
				    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
				cur = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 0));
				pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 0), cur);
				pc_wr(pc_cci[0], PC_CCI_QUEUE_START, 1u << (m * 2u + 0u));
				for (i = 0; i < 100; i++) {
					irq = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
					if (irq & (rep0 | nack0)) break;
					pc_sleep(1);
				}
				if (irq & nack0) {
					printf("PANDORA CAMERA: w33 %s reg=%#x addr-write NACK\n",
					    devs[d].name, reg);
					pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
					pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
					continue;
				}
				/* Q1: read exactly 1 byte */
				pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 1),
				    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave << 4));
				pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 1),
				    PC_CCI_I2C_READ | (1u << 4));
				pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 1),
				    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
				pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
				pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
				cur = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 1));
				pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 1), cur);
				pc_wr(pc_cci[0], PC_CCI_QUEUE_START, 1u << (m * 2u + 1u));
				for (i = 0; i < 100; i++) {
					irq = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
					if (irq & (rep1 | nack1)) break;
					pc_sleep(1);
				}
				level = pc_rd(pc_cci[0], PC_CCI_READ_BUF_LEVEL(m));
				rd = level ? pc_rd(pc_cci[0], PC_CCI_READ_DATA(m)) : 0;
				printf("PANDORA CAMERA: w33 %s reg=%#x raw=%#x buf=%u "
				    "b0=%#x b1=%#x b2=%#x b3=%#x\n",
				    devs[d].name, reg, rd, level,
				    (rd & 0xffu), ((rd >> 8) & 0xffu),
				    ((rd >> 16) & 0xffu), ((rd >> 24) & 0xffu));
				pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
				pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
			}
		}
	}


	/* w27: one A/B control, then a full address sweep with a clean engine
	 * before EVERY transaction. First reliable address-layer measurement
	 * in the C-2b series (w16..w25 never reset between addresses). */
	pc_cci_txn_ab(m, 0x10u);
	{
		unsigned acks = 0;
		printf("PANDORA CAMERA: w30 WRITE-PROBE sweep 0x08..0x77 on M%u "
		    "(android sid wide=0x10 tele=0x2d; 8-bit form 0x20/0x5a)\n", m);
		for (unsigned a = 0x08u; a <= 0x77u; a++)
			acks += pc_cci_write_probe(m, (uint8_t)a);
		printf("PANDORA CAMERA: w27 WRITE-PROBE total=%u ACK addresses "
		    "out of 112\n", acks);
	}
	pc_cci_reset_engine();

	/* w30: Android cam_cci_burst tracepoint shows "CCI0_M1_Q0 ... sid : 0x10"
	 * while vendor dmesg logs "slave_addr:0x20". The vendor value is the
	 * 8-bit form; CCI SET_PARAM needs the 7-bit address (0x20 >> 1 = 0x10).
	 * Same for tele 0x5a -> 0x2d and ultra 0x7a -> 0x3d. w16..w29 wrote the
	 * 8-bit values straight into SET_PARAM, so the controller sent 0x40/0xb4.
	 * This also explains the w23/w24/w26 bit-bang hit sets: M1 hit 0x10 and
	 * M0 hit 0x2d, while the DT/vendor 8-bit values 0x20/0x5a never hit.
	 * Keep both forms so a single boot discriminates the encoding. */
	static const uint8_t scan_addrs[] = {
		0x10u, 0x2du, 0x3du,   /* 7-bit Android sid: wide, tele, ultra */
		0x20u, 0x5au, 0x7au,   /* 8-bit vendor log form (control) */
		0x34u, 0x36u, 0x1au, 0x3au, 0x6au
	};
	for (unsigned ai = 0; ai < sizeof(scan_addrs); ai++) {
		uint8_t slave = scan_addrs[ai];
		/* w32: the shape matrix proved per-transaction timing refresh is the
		 * strongest candidate; apply it to the legacy sweep too. */
		pc_cci_refresh_timing(clk37);
		printf("PANDORA CAMERA: w13 SCAN addr=%#x on M1\n", slave);
		pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
		pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

		/* w17 combined transaction: SET_PARAM + WRITE reg 0x0000 + READ 2b + REPORT */
		/* WRITE+READ in same Q0 => CCI generates REPEATED_START (no STOP between) */
		pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
		    PC_CCI_I2C_SET_PARAM | ((uint32_t)slave << 4));
		pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
		    pc_cci_load_word(PC_CCI_I2C_WRITE | (2u << 4), 0x00u, 0x00u, 0x00u));
		pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
		    PC_CCI_I2C_READ | (2u << 4));
		pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
		    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);

		cur = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 0));
		pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 0), cur);
		pc_wr(pc_cci[0], PC_CCI_QUEUE_START, (1u << (m * 2u + 0u)));

		pc_sleep(10);
		v = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
		printf("PANDORA CAMERA: w17 SCAN addr=%#x IRQ=%#x cur_cmd=%#x\n",
		    slave, v, pc_rd(pc_cci[0], PC_CCI_Qn_CUR_CMD(m, 0)));

		/* NACK check: BIT(29)=M1_Q0, BIT(30)=M1_Q1 (from i2c-qcom-cci.c) */
		if (v & 0x60000000u) {
			printf("PANDORA CAMERA: w17 SCAN addr=%#x -> NACK (irq=%#x)\n", slave, v);
		} else if (v & (1u << (4u + m * 12u))) {
			uint32_t rd0 = pc_rd(pc_cci[0], PC_CCI_READ_DATA(m));
			printf("PANDORA CAMERA: w17 SCAN addr=%#x -> ACK! read_data=%#x\n", slave, rd0);
		} else {
			printf("PANDORA CAMERA: w17 SCAN addr=%#x -> other IRQ=%#x\n", slave, v);
		}

		pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
		pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
		pc_wr(pc_cci[0], PC_CCI_RESET_CMD, PC_CCI_RESET_CMD_MASK);
		pc_sleep(2);
		pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
		pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	}
	/* w30: tele (sensor3) power/reset/MCLK is now part of the unified
	 * Android-mirrored power-up above (steps 0/4/8), BEFORE any M0 xfer. */

	/* Also try M0 (tele, Android sid 0x2d = vendor 8-bit 0x5a>>1, chip-ID
	 * 0x1b7e) with combined transaction. */
	printf("PANDORA CAMERA: w30 TEST: combined SET_PARAM+WRITE+READ+REPORT on M0 (tele sid=0x2d)\n");
	pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, 0xffffffffu);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	m = 0;
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_SET_PARAM | ((uint32_t)0x2du << 4));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    pc_cci_load_word(PC_CCI_I2C_WRITE | (2u << 4), 0x00u, 0x00u, 0x00u));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_READ | (2u << 4));
	pc_wr(pc_cci[0], PC_CCI_Qn_LOAD_DATA(m, 0),
	    PC_CCI_I2C_REPORT | PC_CCI_I2C_REPORT_IRQ_EN);
	pc_wr(pc_cci[0], PC_CCI_Qn_EXEC_WORD_CNT(m, 0),
	    pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(m, 0)));
	pc_wr(pc_cci[0], PC_CCI_QUEUE_START, (1u << (m * 2u + 0u)));
	v = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
	printf("PANDORA CAMERA: w17 M0 IRQ now=%#x\n", v);
	pc_sleep(5);
	v = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
	printf("PANDORA CAMERA: w17 M0 IRQ +5ms=%#x cur_cmd=%#x\n", v,
	    pc_rd(pc_cci[0], PC_CCI_Qn_CUR_CMD(m, 0)));
	{
		int ret = pc_cci_wait_irq(pc_cci[0], 1u << (4u + m * 12u));
		printf("PANDORA CAMERA: w17 M0 wait_irq ret=%d status=%#x\n", ret,
		    pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0));
		if (ret == 0) {
			uint32_t rd0 = pc_rd(pc_cci[0], PC_CCI_READ_DATA(m));
			printf("PANDORA CAMERA: w17 M0 report_status=%#x read_data=%#x\n",
			    pc_rd(pc_cci[0], PC_CCI_Qn_REPORT_STATUS(m, 0)), rd0);
			if ((rd0 & 0xffff) == 0x1b7eu) {
				printf("PANDORA CAMERA: w17 CHIP ID MATCH (tele s5khpe = 0x1b7e)\n");
			} else {
				printf("PANDORA CAMERA: w17 M0 CHIP ID MISMATCH (got %#x, expect 0x1b7e)\n",
				    rd0 & 0xffff);
			}
		}
	}

	/* 7b. w24: verify w23's scattered ACKs are real devices (3 rounds +
	 * pre/post sampling + no-START control). Both sensors still powered. */
	printf("PANDORA CAMERA: w24: disabling CCI0 branch for GPIO bit-bang\n");
	pc_wr(pc_camcc, PC_CCI0_CBCR, pc_rd(pc_camcc, PC_CCI0_CBCR) & ~PC_CBCR_ENABLE);
	pc_sleep(5);
	/* w23 hits on each bus + DT sensor addresses + low/high controls.
	 * Deliberately small: a full 0x08..0x77 sweep x 3 rounds at 3 ms per
	 * edge would stall early boot for ~60 s and risk the watchdog. */
	static const uint8_t m1_addrs[] = {
		0x0cu, 0x10u, 0x20u, 0x21u, 0x51u, 0x59u, /* w23 M1 hits + DT wide */
		0x08u, 0x77u,                              /* controls */
	};
	static const uint8_t m0_addrs[] = {
		0x2du, 0x33u, 0x54u, 0x59u, 0x5cu, 0x5au, /* w23 M0 hits + DT tele */
		0x08u, 0x77u,                              /* controls */
	};
	pc_bb_probe(111, 112, "CCI0_M1(wide 111/112)", m1_addrs,
	    sizeof(m1_addrs) / sizeof(m1_addrs[0]));
	pc_bb_probe(109, 110, "CCI0_M0(tele 109/110)", m0_addrs,
	    sizeof(m0_addrs) / sizeof(m0_addrs[0]));

	/* 8. Rollback: restore pinmux, power off */
	printf("PANDORA CAMERA: w13 rollback: restore pinmux -> MCLK off -> reset high -> GPIO off -> RPMh off\n");
	for (unsigned i = 0; i < 2; i++) {
		pc_wr(pc_tlmm, PC_GPIO(cci0_m0[i]), 0x1u); /* restore to GPIO pull-down */
		pc_wr(pc_tlmm, PC_GPIO(cci0_m1[i]), 0x1u);
	}
	pc_gpio_set(89, 0, 0, 2, 0);   /* wide MCLK off */
	pc_gpio_set(92, 0, 0, 2, 0);   /* tele MCLK off (w22) */
	pc_gpio_set(106, 0, 0, 2, 1);  /* wide reset high */
	pc_gpio_set(105, 0, 0, 2, 1);  /* tele reset high (w22) */
	pc_gpio_set(107, 0, 0, 2, 0);  /* wide pwr off */
	pc_gpio_set(116, 0, 0, 2, 0);  /* afvdd off */
	pc_gpio_set(113, 0, 0, 2, 0);  /* tele vana+vdig off (w22) */
	pandora_rpmh_resource("L5M_E1", 4, 0);
	pandora_rpmh_resource("B1B_E0", 4, 0);
	pandora_rpmh_resource("B2B_E0", 4, 0);
	pandora_rpmh_resource("L5N_E1", 4, 0); /* tele vaf (w22) */
	pandora_rpmh_resource("L3N_E1", 4, 0); /* tele custom1 (w22) */
	pc_wr(pc_camcc, PC_CCI0_CBCR, pc_rd(pc_camcc, PC_CCI0_CBCR) & ~PC_CBCR_ENABLE);
	printf("PANDORA CAMERA: C-2b-w22 result: pinmux+powered I2C done (see above)\n");
}

static void
pc_w9_power_probe(void)
{
	uint32_t cbcr_before, cmd_before, cfg_before;
	uint16_t id = 0;
	int ret;

	if (!pc_camcc || !pc_cci[0] || !pc_tlmm) {
		printf("PANDORA CAMERA: C-2b-w9 skipped (camcc/cci/tlmm unmapped)\n");
		return;
	}
	cbcr_before = pc_rd(pc_camcc, PC_CCI0_CBCR);
	cmd_before  = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
	cfg_before  = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);
	printf("PANDORA CAMERA: C-2b-w9 power probe (wide sensor) before: "
	    "cbcr=%#x cmd_rcgr=%#x cfg_rcgr=%#x\n",
	    cbcr_before, cmd_before, cfg_before);

	/* 1. CCI0 branch on */
	pc_step("w9 CCI0 branch", PC_CAMCC_PA + PC_CCI0_CBCR);
	pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before | PC_CBCR_ENABLE);
	if (pc_wait_branch_on("w9", PC_CCI0_CBCR) != 0) {
		printf("PANDORA CAMERA: C-2b-w9 branch did NOT come up; abort\n");
		pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before);
		return;
	}

	/* 2. CCI reset (w8 fix) */
	{
		uint32_t rst_st = 0;
		pc_wr(pc_cci[0], PC_CCI_RESET_CMD, PC_CCI_RESET_CMD_MASK);
		for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
			rst_st = pc_rd(pc_cci[0], PC_CCI_IRQ_STATUS_0);
			if (rst_st & PC_BIT(24)) {
				printf("PANDORA CAMERA: w9 CCI reset done (status=%#x)\n",
				    rst_st);
				break;
			}
			pc_sleep(1);
		}
		if (!(rst_st & PC_BIT(24))) {
			printf("PANDORA CAMERA: w9 CCI reset ACK timeout (status=%#x)\n",
			    rst_st);
		}
		/* Clear stale RST_DONE_ACK so it doesn't block queue execution */
		pc_wr(pc_cci[0], PC_CCI_IRQ_CLEAR_0, rst_st);
		pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
		printf("PANDORA CAMERA: w9 CCI IRQ cleared after reset\n");
	}

	/* 3. Vote RPMh rails for wide sensor */
	printf("PANDORA CAMERA: w9 RPMh: L5M_E1 1800mV, B1B_E0 3400mV, B2B_E0 2704mV\n");
	pandora_rpmh_resource("L5M_E1", 0, 1800);
	pandora_rpmh_resource("L5M_E1", 4, 1);
	pandora_rpmh_resource("B1B_E0", 0, 3400);
	pandora_rpmh_resource("B1B_E0", 4, 1);
	pandora_rpmh_resource("B2B_E0", 0, 2704);
	pandora_rpmh_resource("B2B_E0", 4, 1);
	pc_sleep(1);

	/* 4. GPIO power enables: GPIO 107 (wide AVDD/DVDD), GPIO 116 (AFVDD) */
	printf("PANDORA CAMERA: w9 GPIO: 107=high (wide pwr), 116=high (afvdd)\n");
	pc_gpio_set(107, 0, 0, 2, 1);   /* GPIO 107 high, 2mA */
	pc_gpio_set(116, 0, 0, 2, 1);   /* GPIO 116 high, 2mA */
	pc_sleep(1);                     /* 100us ramp + settle */

	/* 5. Assert reset (GPIO 106 low) */
	printf("PANDORA CAMERA: w9 GPIO 106=low (reset assert)\n");
	pc_gpio_set(106, 0, 0, 2, 0);   /* reset low */
	pc_sleep(10);                    /* 10ms hold */

	/* 6. Enable MCLK (GPIO 89 as cam_mclk, func=1, 8mA) */
	printf("PANDORA CAMERA: w9 GPIO 89=cam_mclk (func=1, 8mA)\n");
	pc_gpio_set(89, 1, 0, 8, -1);   /* function 1 = cam_mclk, 8mA, no OE */
	pc_sleep(2);                     /* settle */

	/* 7. CCI timing (19.2MHz Standard) + IRQ mask */
	{
		static const uint32_t timings[][5] = {
			{ 78u << 16 | 114u, 28u << 16 | 28u, 10u << 16 | 77u, 118u, 0x161u },
		};
		for (unsigned m = 0; m < 2; m++) {
			pc_wr(pc_cci[0], PC_CCI_SCL_CTL(m), timings[0][0]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_0(m), timings[0][1]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_1(m), timings[0][2]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_2(m), timings[0][3]);
			pc_wr(pc_cci[0], PC_CCI_MISC_CTL(m), timings[0][4]);
		}
	}
	pc_wr(pc_cci[0], PC_CCI_IRQ_MASK_0,
	    0x1u | 0x10u | 0x100u | 0x1000u | 0x10000u | 0x100000u
	    | PC_BIT(24) | 0x18000ee6u | 0x60ee6000u);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);

	/* 8. Read chip-ID (wide: slave 0x20 on M1) */
	printf("PANDORA CAMERA: w9 I2C: M1 slave=0x20 (wide) expect=0x5058\n");
	id = 0;
	ret = pc_cci_read_reg16(pc_cci[0], 1, 0x20, &id);
	if (ret == 0 && id == 0x5058u) {
		printf("PANDORA CAMERA: C-2b-w9 wide CHIP ID MATCH (%#x)\n", id);
	} else if (ret == 0) {
		printf("PANDORA CAMERA: C-2b-w9 wide chip_id=%#x (expect 0x5058) "
		    "MISMATCH\n", id);
	} else {
		printf("PANDORA CAMERA: C-2b-w9 wide -> NACK/timeout (ret=%d)\n",
		    ret);
	}

	/* Also try tele (slave 0x5a on M0) -- no power for tele, just check bus */
	printf("PANDORA CAMERA: w9 I2C: M0 slave=0x5a (tele) expect=0x1b7e\n");
	id = 0;
	ret = pc_cci_read_reg16(pc_cci[0], 0, 0x5a, &id);
	if (ret == 0 && id == 0x1b7eu) {
		printf("PANDORA CAMERA: C-2b-w9 tele CHIP ID MATCH (%#x)\n", id);
	} else if (ret == 0) {
		printf("PANDORA CAMERA: C-2b-w9 tele chip_id=%#x (expect 0x1b7e) "
		    "MISMATCH\n", id);
	} else {
		printf("PANDORA CAMERA: C-2b-w9 tele -> NACK/timeout (ret=%d)\n",
		    ret);
	}

	/* 9. Rollback in reverse */
	printf("PANDORA CAMERA: w9 rollback: MCLK off -> reset high -> GPIO off -> RPMh off\n");
	pc_gpio_set(89, 0, 0, 2, -1);   /* GPIO 89 back to GPIO func */
	pc_gpio_set(106, 0, 0, 2, 1);  /* reset deassert */
	pc_sleep(1);
	pc_gpio_set(107, 0, 0, 2, 0);  /* wide power off */
	pc_gpio_set(116, 0, 0, 2, 0);  /* afvdd off */
	pandora_rpmh_resource("L5M_E1", 4, 0);
	pandora_rpmh_resource("B1B_E0", 4, 0);
	pandora_rpmh_resource("B2B_E0", 4, 0);

	/* restore timing to saved values (restore original SCL/SDA) */
	pc_wr(pc_cci[0], PC_CCI_SCL_CTL(0), pc_rd(pc_cci[0], PC_CCI_SCL_CTL(0)));
	/* (timing restore is best-effort; the values written are the standard set) */

	pc_wr(pc_camcc, PC_CCI0_CBCR, cbcr_before);
	printf("PANDORA CAMERA: C-2b-w9 cleanup: cbcr=%#x cmd_rcgr=%#x cfg_rcgr=%#x\n",
	    pc_rd(pc_camcc, PC_CCI0_CBCR), pc_rd(pc_camcc, PC_CCI0_CMD_RCGR),
	    pc_rd(pc_camcc, PC_CCI0_CFG_RCGR));
	printf("PANDORA CAMERA: C-2b-w9 result: power+I2C probe done "
	    "(see CHIP ID / NACK lines above)\n");
}
static void
pc_w1_bringup(void)
{
	static const uint32_t critical[] = { 0x21398u, 0x21390u, 0x21364u, 0x21368u };
	uint32_t gdscr0, core0, top0, cfg, gdscr_now;
	uint32_t cci0_0 = 0;
	uint32_t cmd0 = 0, cfg0 = 0, cmd_restored = 0, cfg_restored = 0;
	int ret = 0, down_ret;
	bool gdsc_up = false, branch_up = false, restored, power_down_ok = false;
	bool core_ahb_stuck = false;
	bool w2_up = false, w2_ran = false, root_reparked = false, w2_clean = true;

	printf("PANDORA CAMERA: C-2b-w1 bring-up starts (GDSC + 2 AHB branches; "
	    "no rail vote, no RCG, no CCI, no GPIO)\n");

	/* Precondition: the critical CBCRs were enabled at boot (C-2b-p read
	 * 0x08000001 on all four). If they are not, write nothing at all. */
	for (unsigned i = 0; i < sizeof(critical) / sizeof(critical[0]); i++) {
		cfg = pc_rd(pc_camcc, critical[i]);
		printf("PANDORA CAMERA: w1 critical +%#x = %#x\n", critical[i], cfg);
		if (!(cfg & PC_CBCR_ENABLE)) {
			printf("PANDORA CAMERA: w1 ABORT: critical CBCR +%#x has no enable bit; no write issued\n",
			    critical[i]);
			return;
		}
	}

	gdscr0 = pc_rd(pc_camcc, PC_GDSCR);
	core0 = pc_rd(pc_camcc, PC_CORE_AHB_CBCR);
	top0 = pc_rd(pc_camcc, PC_CAM_TOP_AHB_CBCR);
	printf("PANDORA CAMERA: w1 before: gdscr=%#x cfg_gdscr=%#x core_ahb=%#x cam_top_ahb=%#x\n",
	    gdscr0, pc_rd(pc_camcc, PC_CFG_GDSCR), core0, top0);

	/* 1. TITAN_TOP GDSC: clear SW_COLLAPSE, poll CFG_GDSCR bit 16. */
	pc_step("w1 GDSC enable", PC_CAMCC_PA + PC_GDSCR);
	pc_wr(pc_camcc, PC_GDSCR, gdscr0 & ~PC_GDSC_SW_COLLAPSE);
	printf("PANDORA CAMERA: w1 wrote gdscr=%#x (SW_COLLAPSE cleared)\n",
	    pc_rd(pc_camcc, PC_GDSCR));
	ret = pc_wait_gdsc_up();
	if (ret) {
		printf("PANDORA CAMERA: w1 GDSC ERROR %d (power-up complete never observed)\n", ret);
	} else {
		gdsc_up = true;
		pc_sleep(1);                 /* upstream udelay(1) after toggle */
		pc_wr(pc_camcc, PC_GDSCR, pc_rd(pc_camcc, PC_GDSCR) | PC_GDSC_RETAIN_FF);
		printf("PANDORA CAMERA: w1 GDSC up: gdscr=%#x cfg_gdscr=%#x\n",
		    pc_rd(pc_camcc, PC_GDSCR), pc_rd(pc_camcc, PC_CFG_GDSCR));
	}

	/* 2. CORE_AHB: BRANCH_HALT_DELAY has no halt bit, just a delay. */
	if (ret == 0) {
		pc_step("w1 CORE_AHB", PC_CAMCC_PA + PC_CORE_AHB_CBCR);
		pc_wr(pc_camcc, PC_CORE_AHB_CBCR, core0 | PC_CBCR_ENABLE);
		pc_sleep(1);                 /* upstream udelay(10) */
		cfg = pc_rd(pc_camcc, PC_CORE_AHB_CBCR);
		/* camcc-kaanapali.c: cam_cc_core_ahb_clk is an ordinary
		 * clk_branch2 with enable_mask BIT(0), not a critical or
		 * hardware-voted clock. A missing readback bit is therefore an
		 * unexplained observation, not a BRANCH_HALT_DELAY quirk. */
		core_ahb_stuck = !(cfg & PC_CBCR_ENABLE);
		printf("PANDORA CAMERA: w1 core_ahb now=%#x enable_stuck=%s "
		    "(BRANCH_HALT_DELAY has no halt poll)\n",
		    cfg, core_ahb_stuck ? "YES" : "no");

		/* 3. CAM_TOP_AHB: BRANCH_HALT, poll CLK_OFF clearing. */
		pc_step("w1 CAM_TOP_AHB", PC_CAMCC_PA + PC_CAM_TOP_AHB_CBCR);
		pc_wr(pc_camcc, PC_CAM_TOP_AHB_CBCR, top0 | PC_CBCR_ENABLE);
		ret = pc_wait_branch_on("w1", PC_CAM_TOP_AHB_CBCR);
		if (ret) {
			printf("PANDORA CAMERA: w1 CAM_TOP_AHB ERROR %d (CLK_OFF never cleared)\n", ret);
		} else {
			branch_up = true;
		}
	}

	/* A/B snapshot while (if) the domain is up. CCI0's own branch and RCG
	 * were deliberately left off, so a zero CCI timing register here is the
	 * expected state, NOT a failure of w1. */
	printf("PANDORA CAMERA: w1 A/B snapshot: gdscr=%#x cfg_gdscr=%#x core_ahb=%#x "
	    "cam_top_ahb=%#x cci0_cbcr=%#x\n",
	    pc_rd(pc_camcc, PC_GDSCR), pc_rd(pc_camcc, PC_CFG_GDSCR),
	    pc_rd(pc_camcc, PC_CORE_AHB_CBCR), pc_rd(pc_camcc, PC_CAM_TOP_AHB_CBCR),
	    pc_rd(pc_camcc, 0x21268u));
	if (pc_cci[0]) {
		printf("PANDORA CAMERA: w1 CCI0 m0 scl_ctl=%#x (CCI branch/RCG untouched; "
		    "zero is expected)\n", pc_rd(pc_cci[0], 0x100u));
	}
	pc_w1_cci_snapshot();

	/* C-2b-w2 runs while the GDSC is still up. It reads the CCI0 RCG state
	 * and writes only the CCI0 branch CBCR. The parent RCG is in ROOT_OFF
	 * (C-2b-p), so "branch not on" is an expected possible outcome and is
	 * reported as its own result; it never changes the w1 verdict. */
	pc_w2_dump();
	if (gdsc_up && branch_up) {
		w2_ran = true;
		w2_up = pc_w2_branch(&cci0_0, &cmd0, &cfg0);
		printf("PANDORA CAMERA: C-2b-w2 result: branch_up=%s cmd_rcgr=%#x root_off=%s "
		    "-> %s (exploratory; does not gate the w1 verdict)\n",
		    w2_up ? "yes" : "no",
		    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR),
		    (pc_rd(pc_camcc, PC_CCI0_CMD_RCGR) & PC_CMD_ROOT_OFF) ? "yes" : "no",
		    w2_up ? "BRANCH ON" : "BRANCH NOT ON");
	} else {
		printf("PANDORA CAMERA: C-2b-w2 skipped (GDSC or CAM_TOP_AHB not up)\n");
	}

	/* C-2b-w5 runs while the GDSC is still up (same gate as w2). It switches
	 * the CCI0 RCG source from XO to PLL0_OUT_EVEN/16 (37.5 MHz) via the cached
	 * clk_rcg2_shared_set_rate handshake, then rolls the RCG back. No PLL/RCG M/N
	 * register is touched; it does NOT gate the w1 verdict. */
	if (gdsc_up && branch_up) {
		pc_w13_pinnmux_i2c();
	}

	/* 4. Rollback in reverse order, always. Restore the exact values read
	 * before the probe, so no camera state is left changed by a diagnostic. */
	pc_step("w1 rollback", PC_CAMCC_PA + PC_GDSCR);
	if (w2_ran) {
		pc_wr(pc_camcc, PC_CCI0_CBCR, cci0_0);
		/* Read while the GDSC is still up 闁?the same condition as the
		 * before/after reads 闁?so the RCG comparison is meaningful.
		 * w2 never writes CMD_RCGR; if the hardware does not re-park the
		 * root on branch disable, the probe has left state behind and
		 * must say so rather than claiming a clean rollback. */
		cmd_restored = pc_rd(pc_camcc, PC_CCI0_CMD_RCGR);
		cfg_restored = pc_rd(pc_camcc, PC_CCI0_CFG_RCGR);
		root_reparked = (cmd_restored & PC_CMD_ROOT_OFF) != 0;
		w2_clean = root_reparked && (cmd_restored == cmd0) &&
		    (cfg_restored == cfg0);
		printf("PANDORA CAMERA: C-2b-w3 cleanup: cmd_rcgr=%#x (before=%#x) "
		    "cfg_rcgr=%#x (before=%#x) root_reparked=%s -> %s\n",
		    cmd_restored, cmd0, cfg_restored, cfg0,
		    root_reparked ? "yes" : "no",
		    w2_clean ? "CLEAN" : "LEFTOVER (probe changed CCI0 RCG state)");
	}
	pc_wr(pc_camcc, PC_CAM_TOP_AHB_CBCR, top0);
	pc_wr(pc_camcc, PC_CORE_AHB_CBCR, core0);
	pc_wr(pc_camcc, PC_GDSCR, gdscr0);
	/* Upstream gdsc_disable() polls CFG_GDSCR POWER_DOWN_COMPLETE (bit 15).
	 * A single read is not proof the domain returned to OFF. */
	down_ret = pc_wait_gdsc_down();
	if (down_ret) {
		printf("PANDORA CAMERA: w1 GDSC-DOWN ERROR %d (power-down complete never observed)\n",
		    down_ret);
	} else {
		power_down_ok = true;
	}
	gdscr_now = pc_rd(pc_camcc, PC_GDSCR);
	cfg = pc_rd(pc_camcc, PC_CFG_GDSCR);
	/* Compare software control bits only. GDSCR high bits are live hardware
	 * status and never read back the written value (PC_GDSCR_CTRL_MASK). */
	restored = (((gdscr_now ^ gdscr0) & PC_GDSCR_CTRL_MASK) == 0) &&
	    (pc_rd(pc_camcc, PC_CORE_AHB_CBCR) == core0) &&
	    (pc_rd(pc_camcc, PC_CAM_TOP_AHB_CBCR) == top0) &&
	    (!w2_ran || (pc_rd(pc_camcc, PC_CCI0_CBCR) == cci0_0));
	printf("PANDORA CAMERA: w1 rollback: gdscr=%#x ctrl_mask=%#x cfg_gdscr=%#x "
	    "(power_down_bit=%s) core_ahb=%#x cam_top_ahb=%#x cci0_cbcr=%#x "
	    "restored=%s power_down=%s\n",
	    gdscr_now, PC_GDSCR_CTRL_MASK, cfg,
	    (cfg & PC_CFG_GDSC_PWR_DOWN) ? "set" : "clear",
	    pc_rd(pc_camcc, PC_CORE_AHB_CBCR), pc_rd(pc_camcc, PC_CAM_TOP_AHB_CBCR),
	    pc_rd(pc_camcc, PC_CCI0_CBCR),
	    restored ? "yes" : "NO", power_down_ok ? "yes" : "NO");
	if (w2_ran) {
		/* Cross-check after the GDSC is off: C-2b-p read 0x80000000 for
		 * CMD_RCGR in that state. Read-only; no RCG write. */
		printf("PANDORA CAMERA: w3 post-GDSC-off cmd_rcgr=%#x cfg_rcgr=%#x "
		    "(C-2b-p baseline 0x80000000)\n",
		    pc_rd(pc_camcc, PC_CCI0_CMD_RCGR),
		    pc_rd(pc_camcc, PC_CCI0_CFG_RCGR));
	}
	if (core_ahb_stuck) {
		printf("PANDORA CAMERA: w1 CORE_AHB enable_stuck: BIT(0) did not read back; "
		    "unresolved observation, NOT a success. It is reported separately and "
		    "does not enter the verdict, whose target is the GDSC + CAM_TOP_AHB path.\n");
	}
	printf("PANDORA CAMERA: C-2b-w1 result: gdsc_up=%s branch_up=%s restored=%s "
	    "power_down=%s core_ahb_enable_stuck=%s w2_cleanup=%s%s\n",
	    gdsc_up ? "yes" : "no", branch_up ? "yes" : "no",
	    restored ? "yes" : "no", power_down_ok ? "yes" : "no",
	    core_ahb_stuck ? "YES" : "no",
	    w2_ran ? (w2_clean ? "CLEAN" : "LEFTOVER") : "n/a",
	    (gdsc_up && branch_up && restored && power_down_ok) ? " -> PASS" : " -> NOT PASS");
}

static void
pc_tlmm_dump(void)
{
	/* CCI I2C SDA/SCL pins (DT pinctrl cci0/1/2): mux function is
	 * cci_i2c_sdaN / sclN. TLMM CTL: func [5:2]. Print the current CTL so
	 * a later mux step has a before-picture. No pin is driven here. */
	static const uint8_t pins[] = {109, 110, 111, 112, 113, 114, 107, 160, 108, 149, 115, 116,
	    89, 106, 92, 105};
	printf("PANDORA CAMERA: TLMM CCI/sensor pins (ctl/value):\n");
	for (unsigned i = 0; i < sizeof(pins); i++) {
		printf("PANDORA CAMERA:   gpio%u ctl=%#x val=%#x\n", pins[i],
		    pc_rd(pc_tlmm, PC_GPIO(pins[i])), pc_rd(pc_tlmm, PC_GPIO(pins[i]) + 4));
	}
}

/* Power up the front (ov50m) and ultra (s5kjn5) sensors that live on the QUP
 * I2C bus (SE9 @0x884000 / SE8 @0x880000). They are reachable ONLY through a
 * QUP GENI I2C master, which the driver does not implement yet, so this helper
 * does the SAFE half only: rails + reset sequencing, no I2C traffic. DT
 * authority (Android DTBO overlay, resolved via __fixups__ -> __symbols__):
 *   front  cam-sensor1: MCLK2 pad=TLMM 91, reset=TLMM 3,  7-bit reg=0x10,
 *           vio=L5M_E1 vdig=L1N_E1 vana=L6N_E1 vaf=L4N_E1,
 *           bob1=B1B_E0 bob2=B2B_E0 (shared with wide/tele, not re-voted)
 *   ultra  cam-sensor2: MCLK4 pad=TLMM 93, reset=TLMM 7,  7-bit reg=0x36,
 *           vio=L5M_E1 vdig=L2M_E1 vana=L4M_E1 vaf=L3M_E1 v_custom2=L6M_E1,
 *           bob2=B2B_E0 (shared, not re-voted)
 * reset is active-low (gpios flags=0), same as wide/tele. BOB1/BOB2 are already
 * voted by pc_sensor_power_up() above, so we skip them. MCLK pads are
 * deliberately NOT muxed: the clock sources are enabled but no signal is driven
 * to the sensors while they sit in reset, and we do no I2C. Opt-in via
 * pandora_camera=3 (pc_level >= 3). */
static void
pc_sensor_power_up_uf(void)
{
	/* assert both resets (active low) before any rail comes up */
	pc_gpio_set(3, 0, 0, 2, 0);   /* front reset assert (low) */
	pc_gpio_set(7, 0, 0, 2, 0);   /* ultra reset assert (low) */
	pc_sleep(1);

	/* front rails (regulator-names order: vio vdig vana vaf bob bob2) */
	(void)pandora_rpmh_resource("L5M_E1", 0, 1800);   /* vio  (shared, idempotent) */
	(void)pandora_rpmh_resource("L5M_E1", 4, 1);
	pc_sleep(1);
	(void)pandora_rpmh_resource("L1N_E1", 0, 1200);   /* vdig */
	(void)pandora_rpmh_resource("L1N_E1", 4, 1);
	pc_sleep(1);
	(void)pandora_rpmh_resource("L6N_E1", 0, 2800);   /* vana */
	(void)pandora_rpmh_resource("L6N_E1", 4, 1);
	pc_sleep(1);
	(void)pandora_rpmh_resource("L4N_E1", 0, 1800);   /* vaf  */
	(void)pandora_rpmh_resource("L4N_E1", 4, 1);
	pc_sleep(1);

	/* ultra rails (regulator-names order: vio vdig vana vaf v_custom2 bob2) */
	(void)pandora_rpmh_resource("L5M_E1", 0, 1800);   /* vio  (shared, idempotent) */
	(void)pandora_rpmh_resource("L5M_E1", 4, 1);
	pc_sleep(1);
	(void)pandora_rpmh_resource("L2M_E1", 0, 1104);   /* vdig */
	(void)pandora_rpmh_resource("L2M_E1", 4, 1);
	pc_sleep(1);
	(void)pandora_rpmh_resource("L4M_E1", 0, 2200);   /* vana */
	(void)pandora_rpmh_resource("L4M_E1", 4, 1);
	pc_sleep(1);
	(void)pandora_rpmh_resource("L3M_E1", 0, 2900);   /* vaf  */
	(void)pandora_rpmh_resource("L3M_E1", 4, 1);
	pc_sleep(1);
	(void)pandora_rpmh_resource("L6M_E1", 0, 2800);   /* v_custom2 */
	(void)pandora_rpmh_resource("L6M_E1", 4, 1);
	pc_sleep(1);

	/* release resets (active low -> high) */
	pc_gpio_set(3, 0, 0, 2, 1);   /* front reset release */
	pc_sleep(1);
	pc_gpio_set(7, 0, 0, 2, 1);   /* ultra reset release */
	pc_sleep(3);
	printf("PANDORA CAMERA: power_up_uf done (front gpio3 / ultra gpio7)\n");
}

/* Stage D driver bring-up. Unlike the C-2b probes this does NOT roll the
 * sensor back off: it leaves wide+tele powered and CCI0 configured so the
 * driver read/write helpers (or a later init-table pass) can use them. The
 * init table itself is still sourced from Android -- see pc_sensor_init(). */
static unsigned
pc_sensor_power_up(void)
{
	int clk37;
	uint32_t ctl;
	/* 1:1 mirror of Android cam_sensor_power_up() on THIS device
	 * (docs/CAMERA_C2B_ANDROID_POWER_SEQUENCE.md). reset-first, then rails
	 * ~1 ms apart, MCLK 19.2 MHz XO, reset release, CCI0 37.5 MHz. */
	/* The probe bringup rolls back at the end and powers the TITAN_TOP GDSC
	 * down (w13/w1 rollback: power_down=yes). CCI0 lives inside that domain:
	 * with it down, CCI register reads return 0 and writes are dropped
	 * (w35: rdm Q0 cur=0 irq=0 while the pre-rollback probe reads worked).
	 * Bring the domain back up exactly like w1: clear SW_COLLAPSE, poll
	 * POWER_UP_COMPLETE, RETAIN_FF, then CORE_AHB + CAM_TOP_AHB branches. */
	{
		uint32_t g = pc_rd(pc_camcc, PC_GDSCR);
		if (!(pc_rd(pc_camcc, PC_CFG_GDSCR) & PC_CFG_GDSC_PWR_UP)) {
			pc_wr(pc_camcc, PC_GDSCR, g & ~PC_GDSC_SW_COLLAPSE);
			if (pc_wait_gdsc_up() == 0) {
				pc_sleep(1);
				pc_wr(pc_camcc, PC_GDSCR,
				    pc_rd(pc_camcc, PC_GDSCR) | PC_GDSC_RETAIN_FF);
			} else {
				printf("PANDORA CAMERA: power_up GDSC ERROR "
				    "(power-up complete never observed)\n");
			}
		}
		pc_wr(pc_camcc, PC_CORE_AHB_CBCR,
		    pc_rd(pc_camcc, PC_CORE_AHB_CBCR) | PC_CBCR_ENABLE);
		pc_sleep(1);
		pc_wr(pc_camcc, PC_CAM_TOP_AHB_CBCR,
		    pc_rd(pc_camcc, PC_CAM_TOP_AHB_CBCR) | PC_CBCR_ENABLE);
		(void)pc_wait_branch_on("pu", PC_CAM_TOP_AHB_CBCR);
		printf("PANDORA CAMERA: power_up gdsc=%#x cfg_gdscr=%#x core_ahb=%#x "
		    "cam_top_ahb=%#x\n", pc_rd(pc_camcc, PC_GDSCR),
		    pc_rd(pc_camcc, PC_CFG_GDSCR), pc_rd(pc_camcc, PC_CORE_AHB_CBCR),
		    pc_rd(pc_camcc, PC_CAM_TOP_AHB_CBCR));
	}
	pc_gpio_set(89, 1, 0, 2, -1);   /* MCLK pins: input, func=cam_mclk */
	pc_gpio_set(92, 1, 0, 2, -1);
	pc_gpio_set(106, 0, 0, 2, 0);   /* wide reset assert (low) */
	pc_gpio_set(105, 0, 0, 2, 0);   /* tele reset assert (low) */
	pc_sleep(1);

	(void)pandora_rpmh_resource("B1B_E0", 0, 3400);
	(void)pandora_rpmh_resource("B1B_E0", 4, 1);
	(void)pandora_rpmh_resource("B2B_E0", 0, 2704);
	(void)pandora_rpmh_resource("B2B_E0", 4, 1);
	(void)pandora_rpmh_resource("L5M_E1", 8, 7);
	(void)pandora_rpmh_resource("B1B_E0", 8, 7);
	(void)pandora_rpmh_resource("B2B_E0", 8, 7);
	pc_sleep(1);

	pc_gpio_set(116, 0, 0, 2, 1);   /* wide afvdd */
	pc_sleep(1);
	(void)pandora_rpmh_resource("L5M_E1", 0, 1800);
	(void)pandora_rpmh_resource("L5M_E1", 4, 1);
	pc_sleep(1);
	(void)pandora_rpmh_resource("L3N_E1", 0, 1800);
	(void)pandora_rpmh_resource("L3N_E1", 4, 1);
	(void)pandora_rpmh_resource("L5N_E1", 0, 3300);
	(void)pandora_rpmh_resource("L5N_E1", 4, 1);
	pc_gpio_set(113, 0, 0, 2, 1);   /* tele vana/vdig */
	pc_sleep(1);

	/* MCLK 19.2 MHz from XO (DT clock-rates 0x124f800). Vendor sequence per
	 * cambistmclkcc-canoe.ko + clk-qcom.ko disassembly: CFG=0x00100001
	 * (src=0 bi_tcxo, pre_div=1, vendor flag bit20), CMD UPDATE pulse (bit0,
	 * self-clearing; bit31 is status, not a writable root bit), then CBCR
	 * BIT(0) enable followed by the CLK_OFF (bit31) poll clk_branch2 uses
	 * when halt_check==1. Per-branch readback gives the first on-device
	 * proof that these branches actually toggle. */
	{
		static const uint32_t mclk_cmd[] = { 0x4000u, 0x4038u, 0x4054u, 0x4070u };
		static const uint32_t mclk_cbcr[] = { 0x4018u, 0x4050u, 0x406cu, 0x4088u };
		for (unsigned mi = 0; mi < 4; mi++) {
			uint32_t cbcr = 0u;
			pc_wr(pc_bdistm, mclk_cmd[mi] + 4, 0x00100001u);
			pc_wr(pc_bdistm, mclk_cmd[mi],
			    pc_rd(pc_bdistm, mclk_cmd[mi]) | PC_CMD_UPDATE);
			for (unsigned pi = 0; pi < 50; pi++) {
				if (!(pc_rd(pc_bdistm, mclk_cmd[mi]) & PC_CMD_UPDATE))
					break;
				pc_sleep(1);
			}
			pc_wr(pc_bdistm, mclk_cbcr[mi],
			    pc_rd(pc_bdistm, mclk_cbcr[mi]) | PC_CBCR_ENABLE);
			for (unsigned pi = 0; pi < 200; pi++) {
				cbcr = pc_rd(pc_bdistm, mclk_cbcr[mi]);
				if (!(cbcr & PC_CBCR_CLK_OFF))
					break;
				pc_sleep(1);
			}
			printf("PANDORA CAMERA: MCLK%u on cmd=%#x cfg=%#x cbcr=%#x%s\n",
			    mi, pc_rd(pc_bdistm, mclk_cmd[mi]),
			    pc_rd(pc_bdistm, mclk_cmd[mi] + 4), cbcr,
			    (cbcr & PC_CBCR_CLK_OFF) ? " (CLK_OFF stuck)" : "");
		}
	}
	pc_sleep(1);

	pc_gpio_set(107, 0, 0, 2, 1);   /* wide avdd/dvdd */
	pc_sleep(1);
	pc_gpio_set(106, 0, 0, 2, 1);   /* wide reset release (hold ~17 ms) */
	pc_sleep(18);
	pc_gpio_set(105, 0, 0, 2, 1);   /* tele reset release */
	pc_sleep(3);

	clk37 = pc_cci_clk_37mhz();

	/* pinmux CCI0 I2C pads to cci_i2c function (func=1) */
	{
		static const uint8_t pins[] = { 109u, 110u, 111u, 112u };
		for (unsigned i = 0; i < 4; i++) {
			ctl = pc_rd(pc_tlmm, PC_GPIO(pins[i]));
			ctl = (ctl & ~0x3ffu) | (1u << 2);
			pc_wr(pc_tlmm, PC_GPIO(pins[i]), ctl);
		}
	}
	/* CCI timing for 37.5 MHz Standard (Android running values) */
	{
		static const uint32_t t0[5] = {
			201u << 16 | 174u, 204u << 16 | 231u,
			22u << 16 | 162u, 227u, 0x163u };
		for (unsigned mm = 0; mm < 2; mm++) {
			pc_wr(pc_cci[0], PC_CCI_SCL_CTL(mm), t0[0]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_0(mm), t0[1]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_1(mm), t0[2]);
			pc_wr(pc_cci[0], PC_CCI_SDA_CTL_2(mm), t0[3]);
			pc_wr(pc_cci[0], PC_CCI_MISC_CTL(mm), t0[4]);
		}
	}
	pc_wr(pc_cci[0], PC_CCI_IRQ_MASK_0,
	    0x1u | 0x10u | 0x100u | 0x1000u | 0x10000u | 0x100000u
	    | PC_BIT(24) | 0x18000ee6u | 0x60ee6000u);
	pc_wr(pc_cci[0], PC_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
	if (pc_level >= 3u) {
		pc_sensor_power_up_uf();
	}
	printf("PANDORA CAMERA: driver power_up done clk37=%d\n", clk37);
	return (unsigned)(clk37 > 0);
}

/* v30 experiment (ownership facts closed 2026-11-19/20, see
 * android-cambist-mclk-20261119/FINDINGS.md): the RCG table is authoritative
 * from cambistmclkcc-canoe.ko (mclkN cmd @0x4000+0x1C*N, branch @+0x18,
 * plain clk_rcg2_ops + clk_branch2_ops, HW_CLK_CTRL root), so the MCLK
 * stop path now mirrors the vendor clk_branch2 sequence instead of the
 * earlier speculative RCG ROOT_OFF writes. The sensor-side rail ownership
 * (wide/tele only, MX untouched, BOB1 voltage-only) still follows the
 * provider trace and remains the part to validate on device.
 *
 * Draft intent: cycle the wide+tele resources enabled by pc_sensor_power_up(). The
 * provider-probe trace shows wide shutdown as reset -> VIO/AVDD GPIO -> MCLK0
 * -> AFVDD/BOB2, and tele shutdown as MCLK3 -> reset -> tele-only rails/GPIO.
 * L5M_E1 and B2B_E0 are shared, so release them once after both resets. BOB1
 * is voltage-voted but not disabled in the trace. Tracefs uses global GPIOs;
 * pc_gpio_set() takes TLMM-local pins (global - 512): 619/628/625 -> 107/116/113.
 */
static int
pc_sensor_power_down_probe_pair(void)
{
	static const uint32_t mclk_cmd[] = { 0x4000u, 0x4038u, 0x4054u, 0x4070u };
	static const uint32_t mclk_cbcr[] = { 0x4018u, 0x4050u, 0x406cu, 0x4088u };
	int first_error = 0;

	if (pc_level >= 3u)
		return EBUSY;
	if (!pc_tlmm || !pc_bdistm)
		return ENXIO;

	pc_csiphy_mark("v30 probe-cycle down: assert wide+tele reset");
	pc_gpio_set(106, 0, 0, 2, 0);
	pc_gpio_set(105, 0, 0, 2, 0);
	if ((pc_rd(pc_tlmm, PC_GPIO(106) + 4) & 0x2u) ||
	    (pc_rd(pc_tlmm, PC_GPIO(105) + 4) & 0x2u)) {
		printf("PANDORA CAMERA: v30 reset assertion readback failed\n");
		(void)pandora_log_sync();
		return EIO;
	}
	pc_sleep(1);

	/* Wide shutdown trace drops shared VIO and the AVDD/DVDD GPIO first. */
	int err = pandora_rpmh_resource("L5M_E1", 4, 0);
	if (err) {
		printf("PANDORA CAMERA: v30 L5M_E1 disable failed=%d\n", err);
		if (!first_error) first_error = err;
	}
	pc_gpio_set(107, 0, 0, 2, 0);

	/* Stop the four MCLK branches with the vendor clk_branch2 sequence:
	 * clear CBCR BIT(0), then poll the CLK_OFF status bit (BIT(31), same
	 * register, halt_check==1 semantics) with the vendor-scale timeout
	 * (~200 x 5 ms). The RCGs use plain clk_rcg2_ops whose disable never
	 * touches the CMD register — no park, no writable root bit — so the
	 * previous ROOT_OFF writes are removed (mclk_cmd is kept only for the
	 * final state printout). */
	for (unsigned mi = 0; mi < 4; mi++) {
		uint32_t cbcr = pc_rd(pc_bdistm, mclk_cbcr[mi]);
		pc_wr(pc_bdistm, mclk_cbcr[mi], cbcr & ~PC_CBCR_ENABLE);
		unsigned poll;
		for (poll = 0; poll < 200; poll++) {
			cbcr = pc_rd(pc_bdistm, mclk_cbcr[mi]);
			if (cbcr & PC_CBCR_CLK_OFF)
				break;
			pc_sleep(1);
		}
		if (poll == 200) {
			printf("PANDORA CAMERA: v30 MCLK%u halt timeout cbcr=%#x\n",
			    mi, cbcr);
			if (!first_error) first_error = ETIMEDOUT;
		}
	}
	printf("PANDORA CAMERA: v30 MCLK stopped cmd0=%#x cbcr=%#x/%#x/%#x/%#x\n",
	    pc_rd(pc_bdistm, mclk_cmd[0]), pc_rd(pc_bdistm, mclk_cbcr[0]),
	    pc_rd(pc_bdistm, mclk_cbcr[1]), pc_rd(pc_bdistm, mclk_cbcr[2]),
	    pc_rd(pc_bdistm, mclk_cbcr[3]));
	if (first_error) {
		printf("PANDORA CAMERA: v30 stopped before rail shutdown; MCLK error=%d\n",
		    first_error);
		(void)pandora_log_sync();
		return first_error;
	}

	/* Tele's dedicated rails are released after its MCLK is stopped. */
	err = pandora_rpmh_resource("L5N_E1", 4, 0);
	if (err) {
		printf("PANDORA CAMERA: v30 L5N_E1 disable failed=%d\n", err);
		if (!first_error) first_error = err;
	}
	err = pandora_rpmh_resource("L3N_E1", 4, 0);
	if (err) {
		printf("PANDORA CAMERA: v30 L3N_E1 disable failed=%d\n", err);
		if (!first_error) first_error = err;
	}
	pc_gpio_set(113, 0, 0, 2, 0);

	/* AFVDD GPIO628 and shared BOB2 are the final wide power-down steps. */
	pc_gpio_set(116, 0, 0, 2, 0);
	err = pandora_rpmh_resource("B2B_E0", 4, 0);
	if (err) {
		printf("PANDORA CAMERA: v30 B2B_E0 disable failed=%d\n", err);
		if (!first_error) first_error = err;
	}
	printf("PANDORA CAMERA: v30 probe-cycle down result=%d reset=%#x/%#x "
	    "wide_gpio=%#x/%#x mclk0=%#x mclk3=%#x\n", first_error,
	    pc_rd(pc_tlmm, PC_GPIO(106)), pc_rd(pc_tlmm, PC_GPIO(105)),
	    pc_rd(pc_tlmm, PC_GPIO(107)), pc_rd(pc_tlmm, PC_GPIO(116)),
	    pc_rd(pc_bdistm, mclk_cbcr[0]), pc_rd(pc_bdistm, mclk_cbcr[3]));
	(void)pandora_log_sync();
	return first_error;
}

/* Replay an Android-dumped init table through the real driver write path.
 * width 0 in an entry means "use the sensor family default". Entries are
 * delivered through burst queues (one CCI queue per ~1000-byte payload chunk)
 * so the stream reaches the sensor at the vendor's I2C-bus-bound pace. Opt-in
 * only: called from pc_sensor_init when the pandora_camera_apply boot arg is
 * set. Default widths: wide 8-bit, tele/ultra 16-bit (from the trace's value
 * distribution; per-register width is inferred, not authoritative). */
static int
pc_sensor_apply_tbl(const struct pc_init_reg *t, unsigned n, unsigned master,
    uint8_t slave, unsigned def_width, unsigned cap, const char *name)
{
	unsigned applied = 0, fails = 0, skipped = 0;
	/* v33: burst-queue pacing with a bounded chunk (28 entries ~= 30 queue
	 * words) plus per-register fallback so the table still lands if the
	 * big-burst IRQ timeout recurs (v32: 335-word queues load fine —
	 * CUR_WORD_CNT readback matched — but EXEC silently never fires,
	 * status=0; the per-register 4-word queue always executes). The
	 * fallback keeps the sensor configured while the diagnostic fields
	 * (CUR_CMD / CUR_WORD_CNT / REPORT_STATUS on timeout) bound where the
	 * engine stops. */
	(void)def_width;
	(void)skipped;
	unsigned i = 0;
	while (i < n) {
		if (cap && applied >= cap) {
			break;
		}
		unsigned chunk_end = i + 28u;
		if (chunk_end > n) {
			chunk_end = n;
		}
		if (cap && chunk_end > i + (cap - applied)) {
			chunk_end = i + (cap - applied);
		}
		int ret = pc_cci_write_burst(pc_cci[0], master, slave,
		    t, i, chunk_end, 1);
		if (ret != 0) {
			/* per-register fallback: same entries, proven path */
			for (unsigned j = i; j < chunk_end; j++) {
				unsigned w = t[j].width ? t[j].width : def_width;
				int r2 = pc_cci_write_reg(pc_cci[0], master, slave,
				    t[j].reg, t[j].val, w);
				if (r2 != 0) {
					fails++;
				} else {
					applied++;
				}
			}
		} else {
			applied += chunk_end - i;
		}
		i = chunk_end;
	}
	printf("PANDORA CAMERA: apply %s done applied=%u fails=%u cap=%u\n",
	    name, applied, fails, cap);
	return fails ? EIO : 0;
}

/* v34: vendor packet-accurate replay of the wide table.
 *
 * Evidence (cci_burst_trace.txt, wide session 2558.143..2558.339, 14376
 * writes): the stream is 16 back-to-back packets. Each packet's trace gap
 * equals its own bus time at ~9.5 us/write — so the "~63 ms inter-burst
 * pause" recorded in FINDINGS 9 was a burst-index misread (burst[4] occupies
 * that window; there is no idle gap). Only four gaps exceed the bus-time
 * model and carry real settles: ~24 ms after the power-up packet, and
 * ~5/15/6 ms around the AE + stream-on group. The 0xFFFF blocks are real
 * 929-byte data-port writes (a 0x3288 bank-select write precedes each), not
 * delay pseudo-entries — they stay in the stream untouched.
 *
 * Single variable vs v33: engine setup (reset + timing) runs ONCE per packet
 * instead of once per 28-entry chunk, the vendor's packet boundaries are
 * kept, and only the real settles above are re-inserted. */
struct pc_apply_packet { unsigned end; unsigned dwell_ms; };

static const struct pc_apply_packet pc_wide_pkts[] = {
	{ 1692u, 24u },		/* power-up packet + OVX power settle */
	{ 2621u, 0u },		/* LUT bank 0x20 */
	{ 3552u, 0u },		/* LUT bank 0x30/0x31 */
	{ 7121u, 2u },		/* PLL/timing block */
	{ 8561u, 3u },		/* 0x6400 data-port block (1440 words) */
	{ 9492u, 0u },		/* LUT bank 0x10 */
	{ 9589u, 0u },		/* 97-entry tail */
	{ 9692u, 5u },		/* mode-switch pre-delay */
	{ 9705u, 15u },		/* AE settle before stream-on */
	{ 9720u, 6u },		/* stream-on packet post-settle */
	{ 10651u, 0u },		/* LUT bank 0x11 (stream already on) */
	{ 11582u, 0u },		/* LUT bank 0x12 */
	{ 12513u, 0u },		/* LUT bank 0x13 */
	{ 13444u, 0u },		/* LUT bank 0x14 */
	{ 14375u, 0u },		/* LUT bank 0x14 tail */
	{ 14376u, 0u },		/* final single write */
};

static int
pc_sensor_apply_wide_v34(const char *name, unsigned cap)
{
	unsigned applied = 0, fails = 0, pkt = 0, i = 0;
	unsigned npk = (unsigned)(sizeof(pc_wide_pkts) /
	    sizeof(pc_wide_pkts[0]));

	pc_cci_burst_report = pc_cci_burst_nack = pc_cci_burst_timeout = 0;
	pc_cci_payload_sent = 0;

	while (i < pc_wide_tbl_n && pkt < npk) {
		unsigned end = pc_wide_pkts[pkt].end;
		unsigned first = 1;

		if (end > pc_wide_tbl_n) {
			end = pc_wide_tbl_n;
		}
		if (cap && applied >= cap) {
			break;
		}
		printf("PANDORA CAMERA: v34 pkt %u [%u,%u) dwell=%ums\n",
		    pkt, i, end, pc_wide_pkts[pkt].dwell_ms);
		while (i < end) {
			unsigned chunk_end = i + 28u;
			int ret;

			if (chunk_end > end) {
				chunk_end = end;
			}
			if (cap && chunk_end > i + (cap - applied)) {
				chunk_end = i + (cap - applied);
			}
			ret = pc_cci_write_burst(pc_cci[0], 1, 0x10u,
			    pc_wide_tbl, i, chunk_end, first);
			first = 0;
			if (ret != 0) {
				/* per-register fallback; it resets per write, so the
				 * next burst chunk must redo the engine setup. */
				for (unsigned j = i; j < chunk_end; j++) {
					unsigned w = pc_wide_tbl[j].width ?
					    pc_wide_tbl[j].width : 1u;
					int r2;
					r2 = pc_cci_write_reg(pc_cci[0], 1, 0x10u,
					    pc_wide_tbl[j].reg, pc_wide_tbl[j].val, w);
					if (r2 != 0) {
						fails++;
					} else {
						applied++;
					}
				}
				first = 1;
			} else {
				applied += chunk_end - i;
			}
			i = chunk_end;
			if (cap && applied >= cap) {
				break;
			}
		}
		printf("PANDORA CAMERA: v93 pkt %u bursts report=%u nack=%u "
		    "timeout=%u\n", pkt, pc_cci_burst_report,
		    pc_cci_burst_nack, pc_cci_burst_timeout);
		(void)pandora_log_sync();
		if (pc_wide_pkts[pkt].dwell_ms) {
			pc_sleep(pc_wide_pkts[pkt].dwell_ms);
		}
		pkt++;
	}
	printf("PANDORA CAMERA: apply %s done applied=%u fails=%u "
	    "cap=%u packets=%u v93_nack=%u v93_timeout=%u v95_payload_sent=%u\n",
	    name, applied, fails, cap, pkt, pc_cci_burst_nack,
	    pc_cci_burst_timeout, pc_cci_payload_sent);
	return fails ? EIO : 0;
}

/* Stage D driver init: power up, write the (pending) init table through the
 * real driver write path, then self-check the bus on the driver READ path
 * (pc_cci_read_reg16_timed owns per-transaction reset+timing, no probe block).
 * The init table rows are NOT guessed: they are dumped from Android's running
 * sensor config (vendor tuning bin carries no source). The replay is opt-in
 * (boot arg) so the safe self-check always runs even when replay is off. */
static void
pc_sensor_init(void)
{
	uint16_t id;
	int ret;

	if (!pc_camcc || !pc_cci[0] || !pc_tlmm || !pc_bdistm) {
		printf("PANDORA CAMERA: driver init skipped (mmio not mapped)\n");
		return;
	}
	pc_sensor_power_up();

	/* Opt-in init-table replay. OFF by default. Enable with either
	 *   pandora_camera_apply=1
	 * or (zero-cost alias, cmdline field is only 608 bytes)
	 *   pandora_camera=2
	 * on the boot cmdline to actually write the Android-dumped settings.
	 * wide = CCI0 M1 sid 0x10 (8-bit data); tele = CCI0 M0 sid 0x2d (16-bit).
	 * ultra/front are on QUP I2C (SE8/SE9) and are NOT replayed here -- they
	 * only get a power-up-only sequence at pandora_camera=3 (pc_level==3),
	 * gated separately in pc_sensor_power_up(). Use == 2 so that level 3
	 * stays a pure uf power-up test and does not also replay wide/tele. */
	{
		unsigned apply = 0;
		(void)PE_parse_boot_argn("pandora_camera_apply", &apply,
		    sizeof(apply));
		if (pc_level == 2u && !apply) {
			apply = 1;
		}
		if (apply) {
			/* apply==1 -> full replay; apply>1 -> first N valid entries
			 * (quick write-path verification, single variable). */
			unsigned cap = (apply > 1u) ? apply : 0u;
			pc_sensor_apply_wide_v34("wide", cap);
			pc_sensor_apply_tbl(pc_tele_tbl, pc_tele_tbl_n, 0, 0x2du, 2, cap, "tele");
		}
	}

	/* self-check via the DRIVER read path: read each sensor's chip-id
	 * register (wide ovx10500 @ 0x300a, tele s5khpe @ 0x0000). */
	ret = pc_cci_read_reg16_timed(pc_cci[0], 1, 0x10u, 0x300au, &id);
	if (ret)
		printf("PANDORA CAMERA: driver self-check wide read failed ret=%d\n", ret);
	else
		printf("PANDORA CAMERA: driver self-check wide chip_id=%#x ret=0\n", id);
	ret = pc_cci_read_reg16_timed(pc_cci[0], 0, 0x2du, 0x0000u, &id);
	if (ret)
		printf("PANDORA CAMERA: driver self-check tele read failed ret=%d\n", ret);
	else
		printf("PANDORA CAMERA: driver self-check tele chip_id=%#x ret=0\n", id);
}

/* ---------------------------------------------------------------------------
 * TPG P0 resource bring-up (boot arg pandora_tpg=1). Implements
 * CAMERA_L2_CAMCC_P0_2026-11-12.md 閹?2 steps S1-S8 + S11, direction C: the two
 * GCC camera AXI branches (0x26014/0x26028) are deliberately NOT touched, so
 * "can TPG produce a frame without gcc_axi_hf/sf" becomes a first-hand datum.
 *
 * This path is independent of the verified sensor path (pandora_camera=1/2):
 * no RPMh rail vote, no GPIO, no CCI/QUP traffic, no sensor pin. It only pulls
 * the CAMSS TPG clock/power tree, reads the TPG/CSID/VFE HW version, then powers
 * down in reverse. Read-back-first, bounded polls (PC_POLL_STEPS), a missing
 * status bit is never reported as success. Offsets/bits are the cached
 * camcc-kaanapali.c / gdsc.c / clk-rcg2.c facts cross-checked in 閹?2; the RCG
 * divider field is hid = 2*div - 1 (verified CCI0 0x0010021f, 閹?2.2).
 * ------------------------------------------------------------------------- */

/* GDSCR offsets (閹?.1). TITAN_TOP is PC_GDSCR; CFG_GDSCR is always gdscr+4. */
#define PC_TFE0_GDSCR   0x21004u
#define PC_TFE1_GDSCR   0x21080u
#define PC_TFE2_GDSCR   0x210e4u

/* S7/S8 branch CBCRs (閹?), in enable order. CORE_AHB (0x21348) is handled
 * separately: BRANCH_HALT_DELAY has no halt bit, so it is enable+delay only. */
static const uint32_t pc_tpg_branches[] = {
	0x2137cu, 0x2136cu, 0x212f8u, 0x212e4u, 0x21330u, /* cpas_ahb/fast_ahb/nrt/rt/qdss */
	0x20020u, 0x212bcu, 0x21030u, 0x2105cu,           /* csiphy_rx/csid/vfe0/vfe0_fast_ahb */
	0x21040u, 0x210bcu, 0x21120u                      /* cpas_vfe0/1/2 (all three, v24) */
};
#define PC_TPG_NBRANCH  (sizeof(pc_tpg_branches) / sizeof(pc_tpg_branches[0]))

/* S6 RCGs: cmd_rcgr, SRC_SEL, hid (=2*div-1). 閹?2.3. */
struct pc_tpg_rcg { uint32_t cmd; unsigned sel; unsigned hid; const char *name; };
static const struct pc_tpg_rcg pc_tpg_rcgs[] = {
	/* v59: Android clk_summary on this device reads
	 *   cam_cc_cphy_rx_clk_src 266666667
	 *   cam_cc_csiphy0_clk     266666667
	 *   cam_cc_csid_csiphy_rx_clk 266666667
	 *   cam_cc_csi0phytimer_clk_src 400000000
	 * but every probe through v58 programmed cphy_rx as PLL0_MAIN/3 = 400 MHz.
	 * The PHY's bit-clock side was therefore 1.5x too fast while the CSID
	 * wrapper ran at 266.67, which is exactly the kind of mismatch that
	 * yields SOT/trio blips and corrupted CPHY headers instead of packets.
	 * PLL0_MAIN/4.5 = 266.7 MHz needs hid=8 (div=(hid+1)/2=4.5), the same
	 * 0x00100108 value the timer experiment already used. csid stays at
	 * 400 MHz; only its PHY-side parent is corrected. */
	{ 0x21064u, 1u, 8u,  "cphy_rx" },       /* PLL0_MAIN/4.5 = 266.7 MHz */
	{ 0x212a4u, 1u, 5u,  "csid" },          /* PLL0_MAIN/3   = 400 MHz */
	{ 0x21018u, 6u, 1u,  "tfe_0" },         /* PLL3_EVEN/1   = 360.28 MHz */
	{ 0x212ccu, 1u, 4u,  "camnoc_rt_axi" }, /* PLL0_MAIN/2.5 = 480 MHz */
	{ 0x200dcu, 2u, 3u,  "fast_ahb" },      /* PLL0_EVEN/2   = 300 MHz */
	{ 0x20100u, 2u, 14u, "slow_ahb" }       /* PLL0_EVEN/7.5 = 80 MHz */
};
#define PC_TPG_NRCG  (sizeof(pc_tpg_rcgs) / sizeof(pc_tpg_rcgs[0]))

/* Diagnostic: the first TPG boots froze before the 3 s log flush, leaving a
 * stale log. pandora_log_sync() (sweet_ufs.c) forces a thread-safe flush, so
 * printing + syncing before each step keeps the last completed step on disk
 * even if the next step freezes the kernel. */
static void
pc_tpg_mark(const char *msg)
{
	printf("PANDORA TPG: %s\n", msg);
	(void)pandora_log_sync();
}

static int
pc_tpg_gdsc_up(uint32_t gdscr, const char *name)
{
	uint32_t g = pc_rd(pc_camcc, gdscr);
	if (pc_rd(pc_camcc, gdscr + 4) & PC_CFG_GDSC_PWR_UP) {
		printf("PANDORA TPG: %s gdsc already up gdscr=%#x\n", name, g);
		return 0;
	}
	/* Clear only SW_COLLAPSE; the read-back value keeps the EN_REST/EN_FEW/
	 * CLK_DIS_WAIT fields (閹?.1) intact. */
	pc_wr(pc_camcc, gdscr, g & ~PC_GDSC_SW_COLLAPSE);
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (pc_rd(pc_camcc, gdscr + 4) & PC_CFG_GDSC_PWR_UP) {
			pc_sleep(1);
			pc_wr(pc_camcc, gdscr, pc_rd(pc_camcc, gdscr) | PC_GDSC_RETAIN_FF);
			printf("PANDORA TPG: %s gdsc up gdscr=%#x cfg=%#x\n", name,
			    pc_rd(pc_camcc, gdscr), pc_rd(pc_camcc, gdscr + 4));
			return 0;
		}
		pc_sleep(1);
	}
	printf("PANDORA TPG: %s gdsc ERROR power-up complete never observed\n", name);
	return ETIMEDOUT;
}

static void
pc_tpg_gdsc_down(uint32_t gdscr, const char *name)
{
	pc_wr(pc_camcc, gdscr, pc_rd(pc_camcc, gdscr) | PC_GDSC_SW_COLLAPSE);
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (pc_rd(pc_camcc, gdscr + 4) & PC_CFG_GDSC_PWR_DOWN) {
			printf("PANDORA TPG: %s gdsc down cfg=%#x\n", name,
			    pc_rd(pc_camcc, gdscr + 4));
			return;
		}
		pc_sleep(1);
	}
	printf("PANDORA TPG: %s gdsc down NOT observed (continuing teardown)\n", name);
}

/* TAYCAN_EKO_T(=ELU) alpha-PLL enable, mirroring the verified pc_cci_clk_37mhz
 * sequence. If the PLL is already running we do NOT rewrite config/L/alpha
 * (w35: rewriting a live PLL glitches it); we only ensure the output-enable
 * bits (USER_CTL[2:0], PLL_OUT_MASK=0x7) are set. Returns 0 on running. */
static int
pc_tpg_pll_enable(uint32_t off, uint32_t l_val, uint32_t alpha,
    uint32_t user_ctl, const char *name)
{
	uint32_t mode0 = pc_rd(pc_camcc, off + 0x00);
	uint32_t opmode0 = pc_rd(pc_camcc, off + 0x04);
	if ((opmode0 & 0x1u) && ((mode0 & 0x5u) == 0x5u)) {
		pc_wr(pc_camcc, off + 0x18,
		    pc_rd(pc_camcc, off + 0x18) | (user_ctl & 0x7u));
		printf("PANDORA TPG: %s pll already running mode=%#x opmode=%#x user=%#x\n",
		    name, mode0, opmode0, pc_rd(pc_camcc, off + 0x18));
		return 0;
	}
	pc_wr(pc_camcc, off + 0x20, 0x25c400e7u);
	pc_wr(pc_camcc, off + 0x24, 0x0a8062e0u);
	pc_wr(pc_camcc, off + 0x28, 0xf51dea20u);
	pc_wr(pc_camcc, off + 0x10, l_val);
	pc_wr(pc_camcc, off + 0x14, alpha);
	pc_wr(pc_camcc, off + 0x18, user_ctl);
	pc_wr(pc_camcc, off + 0x1c, 0x2u);
	pc_wr(pc_camcc, off + 0x04, 0x1u);      /* OPMODE: PLL_RUN */
	for (unsigned i = 0; i < 20; i++)
		pc_sleep(1);
	pc_wr(pc_camcc, off + 0x00, pc_rd(pc_camcc, off + 0x00) | 0x5u);
	uint32_t mode = pc_rd(pc_camcc, off + 0x00);
	uint32_t opmode = pc_rd(pc_camcc, off + 0x04);
	if ((opmode & 0x1u) && (mode & 0x1u)) {
		printf("PANDORA TPG: %s pll enabled mode=%#x opmode=%#x l=%#x alpha=%#x\n",
		    name, mode, opmode, pc_rd(pc_camcc, off + 0x10),
		    pc_rd(pc_camcc, off + 0x14));
		return 0;
	}
	pc_wr(pc_camcc, off + 0x00, mode0);
	pc_wr(pc_camcc, off + 0x04, opmode0);
	printf("PANDORA TPG: %s pll NOT enabled -> restored mode=%#x opmode=%#x\n",
	    name, mode0, opmode0);
	return EIO;
}

/* Configure one RCG: force-enable the root (CMD_ROOT_EN) so CMD_UPDATE latches
 * (the w5 lesson), write CFG SRC_SEL/hid preserving HW_CLK_CTRL, commit with
 * CMD_UPDATE and poll it clear. Returns 0 only when the hardware ACKed. */
static int
pc_tpg_rcg_set(const struct pc_tpg_rcg *r)
{
	uint32_t cfg = r->cmd + 4;
	uint32_t cmd0 = pc_rd(pc_camcc, r->cmd);
	uint32_t cfg0 = pc_rd(pc_camcc, cfg);
	pc_wr(pc_camcc, r->cmd, cmd0 | PC_CMD_ROOT_EN);
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (!(pc_rd(pc_camcc, r->cmd) & PC_CMD_ROOT_OFF))
			break;
		pc_sleep(1);
	}
	/* w73 showed cfg0=0x100000 (bit20 CFG_HW_CLK_CTRL set) and M/N/D all
	 * zero: the RCG was running off a hardware divider that has no MND
	 * programmed, so it never produced a clock and every CBCR below it
	 * stayed at CLK_OFF even though PLL0 was locked (mode 0xe0000005).
	 * camcc's csi/phytimer RCGs do not set .hw_clk_ctrl in mainline, so
	 * bit20 must be cleared and the hid field used instead. */
	uint32_t cfg_new = (cfg0 &
	    ~(PC_CFG_SRC_SEL_MASK | PC_CFG_SRC_DIV_MASK | PC_CFG_MODE_MASK |
	    PC_CFG_HW_CLK_CTRL)) |
	    (r->sel << PC_CFG_SRC_SEL_SHIFT) | r->hid;
	pc_wr(pc_camcc, cfg, cfg_new);
	pc_wr(pc_camcc, r->cmd, pc_rd(pc_camcc, r->cmd) | PC_CMD_UPDATE);
	int ret = ETIMEDOUT;
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (!(pc_rd(pc_camcc, r->cmd) & PC_CMD_UPDATE)) {
			ret = 0;
			break;
		}
		pc_sleep(1);
	}
	uint32_t cfg_a = pc_rd(pc_camcc, cfg);
	printf("PANDORA TPG: rcg %s cmd=%#x cfg %#x->%#x sel=%u hid=%u update=%s\n",
	    r->name, pc_rd(pc_camcc, r->cmd), cfg0, cfg_a,
	    (unsigned)((cfg_a & PC_CFG_SRC_SEL_MASK) >> PC_CFG_SRC_SEL_SHIFT),
	    (unsigned)(cfg_a & PC_CFG_SRC_DIV_MASK), ret ? "TIMEOUT" : "acked");
	return ret;
}

/* ---- Camera frame-buffer SMMU lease (apps-smmu@15000000, SID 0x1c00) ----
 * Adapted from the verified pandora_wifi.c:wifi_dma_locked(): scan a free exact
 * stream slot + a disabled unreferenced stage-1 bank + a free ASID, build a
 * native-4K stage-1 table mapping one frame buffer to IOVA 0x100000, program the
 * disabled context and attach the stream. Never touches the GPU kgsl-smmu or
 * another agent's bank (the suite refuses any conflict). Held under the shared
 * pandora_apps_smmu_lock. The mapping is kept alive (no unmap), like WiFi. */
static vm_offset_t pc_smmu_base;
static unsigned pc_smmu_bank, pc_smmu_slot, pc_smmu_asid;
static uint64_t pc_smmu_ctx_off;
static uint32_t pc_smmu_sctlr;
static vm_offset_t pc_frame_va, pc_tables_va;
static uint64_t pc_frame_pa, pc_tables_pa;
static ArmSmmu4KConfig pc_table_config;
static ArmSmmu4KResult pc_table_result;
static ArmSmmu4KContextConfig pc_context;
static ArmSmmu4KStreamState pc_stream_state;
static ArmSmmu4KStreamResult pc_stream_result;
static ArmSmmu4KProgramResult pc_prog_result;

static int pc_smmu_rd32(void *c, size_t o, uint32_t *v)
{ *v = pc_rd((vm_offset_t)c, (uint32_t)o); return 0; }
static int pc_smmu_wr32(void *c, size_t o, uint32_t v)
{ pc_wr((vm_offset_t)c, (uint32_t)o, v); return 0; }
static int pc_smmu_rd64(void *c, size_t o, uint64_t *v)
{
	uint32_t lo = pc_rd((vm_offset_t)c, (uint32_t)o);
	uint32_t hi = pc_rd((vm_offset_t)c, (uint32_t)o + 4);
	*v = ((uint64_t)hi << 32) | lo;
	return 0;
}
static int pc_smmu_wr64(void *c, size_t o, uint64_t v)
{
	pc_wr((vm_offset_t)c, (uint32_t)o, (uint32_t)v);
	pc_wr((vm_offset_t)c, (uint32_t)o + 4, (uint32_t)(v >> 32));
	return 0;
}
static int pc_smmu_barrier(void *c)
{ (void)c; __asm__ volatile("dsb sy" ::: "memory"); return 0; }

static vm_offset_t pc_contig(size_t bytes, uint64_t *pa)
{
	vm_offset_t va = 0;
	if (kmem_alloc_contig(kernel_map, &va, bytes, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS)
		return 0;
	*pa = ptoa_64(pmap_find_phys(kernel_pmap, va));
	return va;
}

static void pc_nocache(vm_offset_t va, size_t bytes)
{
	for (size_t off = 0; off < bytes; off += PAGE_SIZE)
		pmap_set_cache_attributes(pmap_find_phys(kernel_pmap, va + off), VM_WIMG_WCOMB);
	__asm__ volatile("dsb sy" ::: "memory");
}

/* Invalidate (not clean) the data cache for a VA range so a CPU read fetches
 * what a device DMA wrote to physical memory, discarding stale cache lines. */
static void pc_dcache_invalidate(vm_offset_t va, size_t bytes)
{
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uint64_t line = 4ull << ((ctr >> 16) & 0xf);
	va &= ~(line - 1);
	for (vm_offset_t end = va + bytes; va < end; va += line)
		__asm__ volatile("dc ivac, %0" :: "r"(va) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

static int
pc_tpg_smmu_map(void)
{
	pandora_apps_smmu_lock();
	pc_smmu_base = ml_io_map_unmappable(PC_CAM_SMMU_PA, PC_CAM_SMMU_BYTES, VM_WIMG_IO);
	if (!pc_smmu_base) {
		pandora_apps_smmu_unlock();
		printf("PANDORA TPG: SMMU map FAILED\n");
		return ENOMEM;
	}
	uint32_t id0 = pc_rd(pc_smmu_base, 0x20);
	uint32_t id1 = pc_rd(pc_smmu_base, 0x24);
	uint32_t id2 = pc_rd(pc_smmu_base, 0x28);
	unsigned slots = id0 & 255, banks = id1 & 255, s2banks = (id1 >> 16) & 255;
	uint64_t page = (id1 & (1u << 31)) ? 0x10000 : 0x1000;
	uint64_t cbbase = page << (((id1 >> 28) & 7) + 1);
	printf("PANDORA TPG: SMMU id0=%#x id1=%#x id2=%#x slots=%u banks=%u s2=%u page=%#llx cbbase=%#llx\n",
	    id0, id1, id2, slots, banks, s2banks,
	    (unsigned long long)page, (unsigned long long)cbbase);
	(void)pandora_log_sync();
	if (!(id0 & (1u << 27)) || !slots || !banks || banks > 128 || s2banks >= banks ||
	    cbbase + banks * page > PC_CAM_SMMU_BYTES || (id0 & (1u << 8))) {
		pandora_apps_smmu_unlock();
		printf("PANDORA TPG: SMMU unsupported layout\n");
		return ENOTSUP;
	}
	bool used[128] = {false}, asid_used[256] = {false};
	pc_smmu_slot = ~0u;
	for (unsigned s = 0; s < slots; s++) {
		uint32_t smr = pc_rd(pc_smmu_base, 0x800 + s * 4);
		uint32_t s2cr = pc_rd(pc_smmu_base, 0xc00 + s * 4);
		if (!(smr & (1u << 31))) { if (pc_smmu_slot == ~0u) pc_smmu_slot = s; continue; }
		if (((PC_CAM_SID ^ smr) & ~(smr >> 16) & 0x7fff) == 0) {
			pandora_apps_smmu_unlock();
			printf("PANDORA TPG: SMMU SID %#x already owned by slot %u\n", PC_CAM_SID, s);
			return EBUSY;
		}
		if (((s2cr >> 16) & 3) == 0 && (s2cr & 255) < banks) used[s2cr & 255] = true;
	}
	pc_smmu_bank = ~0u;
	for (unsigned b = s2banks; b < banks; b++) {
		uint32_t ctl = pc_rd(pc_smmu_base, (uint32_t)(cbbase + b * page));
		if (!(ctl & 1) && !used[b]) { if (pc_smmu_bank == ~0u) pc_smmu_bank = b; continue; }
		if (ctl & 1) {
			uint64_t ttbr = 0;
			pc_smmu_rd64((void *)pc_smmu_base, cbbase + b * page + 0x20, &ttbr);
			if ((ttbr >> 48) < 256) asid_used[ttbr >> 48] = true;
		}
	}
	unsigned asid = 1;
	while (asid < 256 && asid_used[asid]) asid++;
	if (pc_smmu_slot == ~0u || pc_smmu_bank == ~0u || asid == 256) {
		pandora_apps_smmu_unlock();
		printf("PANDORA TPG: SMMU no free slot/bank/asid (slot=%u bank=%u asid=%u)\n",
		    pc_smmu_slot, pc_smmu_bank, asid);
		return EBUSY;
	}
	pc_smmu_asid = asid;
	ArmSmmu4KIo io = {(void *)pc_smmu_base, PC_CAM_SMMU_BYTES,
	    pc_smmu_rd32, pc_smmu_rd64, pc_smmu_wr32, pc_smmu_wr64, pc_smmu_barrier};
	pc_wr(pc_smmu_base, 0xc00 + pc_smmu_slot * 4, 2u << 16);   /* S2CR -> fault */
	ArmSmmu4KStream route = {pc_smmu_slot, PC_CAM_SID};
	if (ArmSmmu4KCheckFaultedStreams(&io, &route, 1, pc_smmu_bank, &pc_stream_result) != ArmSmmu4KSuccess) {
		pandora_apps_smmu_unlock();
		printf("PANDORA TPG: SMMU CheckFaultedStreams refused\n");
		return EBUSY;
	}
	pc_frame_va = pc_contig(PC_CAM_FRAME_BYTES, &pc_frame_pa);
	pc_tables_va = pc_contig(PC_CAM_TABLE_BYTES, &pc_tables_pa);
	if (!pc_frame_va || !pc_tables_va) {
		pandora_apps_smmu_unlock();
		printf("PANDORA TPG: SMMU contig alloc FAILED\n");
		return ENOMEM;
	}
	pc_nocache(pc_frame_va, PC_CAM_FRAME_BYTES);
	static const uint8_t widths[] = {32, 36, 40, 42, 44, 48};
	unsigned encoding = (id2 >> 4) & 15;
	if (encoding >= sizeof(widths) ||
	    (pc_frame_pa + PC_CAM_FRAME_BYTES) >> widths[encoding] ||
	    (pc_tables_pa + PC_CAM_TABLE_BYTES) >> widths[encoding]) {
		pandora_apps_smmu_unlock();
		printf("PANDORA TPG: SMMU output width unsupported\n");
		return ENOTSUP;
	}
	pc_table_config = (ArmSmmu4KConfig){32, widths[encoding], pc_tables_pa,
	    (PC_CAM_IOVA_LIMIT - PC_CAM_IOVA) / 0x1000};
	ArmSmmu4KRange range = {PC_CAM_IOVA, pc_frame_pa, PC_CAM_FRAME_BYTES,
	    ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
	if (ArmSmmu4KBuild(&pc_table_config, &range, 1, (uint64_t *)pc_tables_va,
	    PC_CAM_TABLE_BYTES / 0x1000, &pc_table_result) != ArmSmmu4KSuccess) {
		pandora_apps_smmu_unlock();
		printf("PANDORA TPG: SMMU Build refused\n");
		return ENOTSUP;
	}
	clean_dcache64(pc_tables_pa, PC_CAM_TABLE_BYTES, TRUE);
	pc_context = (ArmSmmu4KContextConfig){&pc_table_config, NULL, &pc_table_result,
	    NULL, id0, id2, asid, 0, 0, 0};
	pc_wr(pc_smmu_base, (uint32_t)(cbbase + pc_smmu_bank * page + 4), 0);  /* ACTLR */
	if (pc_rd(pc_smmu_base, (uint32_t)(cbbase + pc_smmu_bank * page + 4))) {
		pandora_apps_smmu_unlock();
		printf("PANDORA TPG: SMMU ACTLR not zero\n");
		return EIO;
	}
	if (ArmSmmu4KProgramDisabledContext(&io, pc_smmu_bank, &pc_context, 1000, &pc_prog_result) != ArmSmmu4KSuccess) {
		pandora_apps_smmu_unlock();
		printf("PANDORA TPG: SMMU ProgramDisabledContext refused phase=%u fault=%#x\n",
		    pc_prog_result.phase, pc_prog_result.fault_status);
		return EIO;
	}
	if (ArmSmmu4KAttachStreams(&io, &pc_stream_state, &route, 1, pc_smmu_bank,
	    &pc_context, &pc_stream_result) != ArmSmmu4KSuccess) {
		pandora_apps_smmu_unlock();
		printf("PANDORA TPG: SMMU AttachStreams refused phase=%u\n", pc_stream_result.phase);
		return EIO;
	}
	pc_smmu_ctx_off = cbbase + pc_smmu_bank * page;
	uint32_t ctl = pc_rd(pc_smmu_base, (uint32_t)pc_smmu_ctx_off);
	ctl &= ~(1u << 6);   /* CFIE clear: this port has no fault IRQ dispatcher */
	pc_wr(pc_smmu_base, (uint32_t)pc_smmu_ctx_off, ctl);
	pc_smmu_sctlr = pc_rd(pc_smmu_base, (uint32_t)pc_smmu_ctx_off);
	uint32_t smr = pc_rd(pc_smmu_base, 0x800 + pc_smmu_slot * 4);
	uint32_t s2cr = pc_rd(pc_smmu_base, 0xc00 + pc_smmu_slot * 4);
	uint32_t fsr = pc_rd(pc_smmu_base, (uint32_t)(pc_smmu_ctx_off + 0x58));
	printf("PANDORA TPG: SMMU SID %#x -> bank %u slot %u ASID %u IOVA %#llx pa %#llx bytes %#x\n",
	    PC_CAM_SID, pc_smmu_bank, pc_smmu_slot, pc_smmu_asid,
	    (unsigned long long)PC_CAM_IOVA, (unsigned long long)pc_frame_pa, PC_CAM_FRAME_BYTES);
	printf("PANDORA TPG: SMMU readback SMR=%#x S2CR=%#x SCTLR=%#x FSR=%#x frame_va=%#llx\n",
	    smr, s2cr, pc_smmu_sctlr, fsr, (unsigned long long)pc_frame_va);
	(void)pandora_log_sync();
	pandora_apps_smmu_unlock();
	return 0;
}

/* CSID 1080 RDI aperture (upstream camss-csid-1080.c). CFG0 lives at
 * 0x5480 + 0x200*rdi and CTRL at 0x5488 + 0x200*rdi; CTRL bit0 is
 * START_CMD (1 start, 0 stop). This generation has no
 * HALT/RESUME_AT_FRAME_BOUNDARY state machine, so the gen2 control bits
 * must never be reused here. 0x3080 is not a second RDI instance.
 */
#define PC_RDI_CFG0(rdi)     (0x5480u + 0x200u * (rdi))
#define PC_RDI_CTRL(rdi)     (0x5488u + 0x200u * (rdi))
#define PC_RDI_CFG1(rdi)     (PC_RDI_CFG0(rdi) + 0x14u)
#define PC_RDI_CTRL_START    PC_BIT(0)

/* TPG is its own aperture (tpg0/1/2 @0x093fd000/0x093fe000/0x093ff000),
 * not a CSID+0x600 window. TEST_EN = CTRL_CMD(0x1F4) bit4 is the only
 * frame source on this generation. */
#define PC_TPG0_PA           0x093fd000u
#define PC_TPG1_PA           0x093fe000u
#define PC_TPG_CTRL          0x0064u
#define PC_TPG_CTRL_CMD      0x01f4u
#define PC_TPG_CMD_HW_RESET  PC_BIT(0)
#define PC_TPG_CMD_TEST_EN   PC_BIT(4)
#define PC_TPG_CTRL_4LANE_1VC 0x30u

/* RX_CFG0 TPG route (camss-csid-1080 __csid_configure_rx): bit27 enables
 * the TPG mux and bits 29:28 select the TPG instance. */
#define PC_RX_CFG0_TPG_EN    PC_BIT(27)
#define PC_RX_CFG0_TPG_SEL(n) ((uint32_t)(n) << 28)

/* RDIN wrapper IRQ (0x224 + 0x10*n). RUP_DONE acknowledges a register
 * update; it is not a frame completion and must never gate a capture. */
#define PC_RDIN_IRQ(n)       (0x224u + 0x10u * (n))
#define PC_RDIN_RUP_DONE     PC_BIT(23)
#define PC_RDIN_INPUT_SOF    PC_BIT(12)
#define PC_RDIN_INPUT_EOF    PC_BIT(9)

/* Frame markers. Everything the offline verdict reads lives inside the
 * 4 KiB head window, so a capture that carries only the head is judgeable:
 * [0,16) head sentinel 0xA5, [0x10,0x50) canary, [0xFC0,0x1000) tail
 * sentinel 0x5A. The whole frame is 0xA5 plus those markers, so a
 * full-frame dump can cross-check the true tail.
 */
#define PC_SENT_BYTES        16u
#define PC_CANARY_OFF        0x010u
#define PC_CANARY_BYTES      64u
#define PC_CANARY_BASE       0xc0u
#define PC_SENT_TAIL_OFF     0xfc0u
#define PC_PROBE_WINDOW      0x1000u
#define PC_SENT_HEAD_VAL     0xa5u
#define PC_SENT_TAIL_VAL     0x5au

static void
pc_frame_prefill(void)
{
	volatile uint8_t *fb = (volatile uint8_t *)pc_frame_va;

	if (!pc_frame_va)
		return;
	for (unsigned i = 0; i < PC_CAM_FRAME_BYTES; i++)
		fb[i] = PC_SENT_HEAD_VAL;
	for (unsigned i = 0; i < PC_CANARY_BYTES; i++)
		fb[PC_CANARY_OFF + i] = (uint8_t)(PC_CANARY_BASE + (i & 0x3fu));
	for (unsigned i = 0; i < PC_SENT_BYTES; i++)
		fb[PC_SENT_TAIL_OFF + i] = PC_SENT_TAIL_VAL;
	clean_dcache64(pc_frame_pa, PC_CAM_FRAME_BYTES, TRUE);
	printf("PANDORA TPG: prefill head=0x%02x canary=%u@%#x tail=0x%02x@%#x "
	    "window=%#x frame=%#x\n", PC_SENT_HEAD_VAL, PC_CANARY_BYTES,
	    PC_CANARY_OFF, PC_SENT_TAIL_VAL, PC_SENT_TAIL_OFF, PC_PROBE_WINDOW,
	    PC_CAM_FRAME_BYTES);
	(void)pandora_log_sync();
}

/* Read-only TPG route evidence: bit27 and bits 29:28 show whether the CSID
 * RX is parked on a TPG or still bound to the PHY. */
static void
pc_rx_cfg0_report(vm_offset_t csid, const char *tag)
{
	uint32_t v = pc_rd(csid, 0x880u);

	printf("PANDORA TPG: RX_CFG0[%s]=%#x tpg_en=%u tpg_sel=%u phy_sel=%u "
	    "lane_assign=%#x lane_cnt=%u\n", tag, v, (v >> 27) & 1u,
	    (v >> 28) & 3u, (v >> 20) & 1u, (v >> 4) & 0xffffu, (v & 3u) + 1u);
	(void)pandora_log_sync();
}

/* Read-only RDIN IRQ evidence. RUP_DONE proves the register update landed
 * and says nothing about a frame; SOF/EOF are input-side boundary events. */
static void
pc_rdi_irq_report(vm_offset_t csid, const char *tag)
{
	uint32_t v = pc_rd(csid, PC_RDIN_IRQ(0));

	printf("PANDORA TPG: RDIN_IRQ[%s]=%#x rup_done=%u sof=%u eof=%u\n",
	    tag, v, (v & PC_RDIN_RUP_DONE) ? 1u : 0u,
	    (v & PC_RDIN_INPUT_SOF) ? 1u : 0u,
	    (v & PC_RDIN_INPUT_EOF) ? 1u : 0u);
	(void)pandora_log_sync();
}

/* payload gate (draft): a sticky RX error bit only proves that an error was
 * seen at some point in the stream. Clear the RX IRQ latch, then re-read the
 * CSID1080 counters and the RX status inside the same window: a frame buffer
 * may be consumed as P6 data only when PAYLOAD_CRC (bit25) does not re-latch
 * after the clear (checked at +1 ms and +21 ms) and total_crc_err (0x8C8)
 * is zero and not moving. The counters are cumulative since the CSID reset
 * and are not cleared here, so a prior error keeps the gate closed for the
 * whole stream. */
#define PC_RX_IRQ_PAYLOAD_CRC  (1u << 25)
static int
pc_payload_gate(vm_offset_t csid, const char *tag)
{
	uint32_t rx_before, rx0, rx1, pkts0, pkts1, ecc0, ecc1, crc0, crc1;
	int pass;

	rx_before = pc_rd(csid, 0x1b0u);	/* CSI2_RX_IRQ_STATUS */
	pc_wr(csid, 0x1b8u, 0xffffffffu);	/* RX IRQ clear */
	pc_sleep(1);
	pkts0 = pc_rd(csid, 0x8c0u);		/* total_pkts_rcvd */
	ecc0  = pc_rd(csid, 0x8c4u);		/* stats_ecc */
	crc0  = pc_rd(csid, 0x8c8u);		/* total_crc_err */
	rx0   = pc_rd(csid, 0x1b0u);
	pc_sleep(20);
	pkts1 = pc_rd(csid, 0x8c0u);
	ecc1  = pc_rd(csid, 0x8c4u);
	crc1  = pc_rd(csid, 0x8c8u);
	rx1   = pc_rd(csid, 0x1b0u);

	pass = !(rx0 & PC_RX_IRQ_PAYLOAD_CRC) &&
	    !(rx1 & PC_RX_IRQ_PAYLOAD_CRC) && crc1 == 0u && crc1 == crc0;
	printf("PANDORA PAYLOADGATE: tag=%s csid=%#llx rx_before=%#x "
	    "rx_after_clear=%#x rx_settled=%#x bit24=%u bit25=%u "
	    "pkts0=%#x pkts1=%#x ecc0=%#x ecc1=%#x crc0=%#x crc1=%#x "
	    "dcrc=%d dpkts=%d gate=%s\n",
	    tag, (unsigned long long)csid, rx_before, rx0, rx1,
	    (rx1 & (1u << 24)) ? 1u : 0u,
	    (rx1 & PC_RX_IRQ_PAYLOAD_CRC) ? 1u : 0u,
	    pkts0, pkts1, ecc0, ecc1, crc0, crc1,
	    (int)(crc1 - crc0), (int)(pkts1 - pkts0),
	    pass ? "PASS" : "FAIL");
	(void)pandora_log_sync();
	return pass;
}
/* Increment 2a: drive the TPG->CSID RDI0 path far enough to observe frame
 * events at the CSID, without VFE yet (VFE DMA is increment 2b). Spec:
 * CAMERA_L2_TPG_IMPL_2026-11-12.md 閹? (TPG v2.4.0), 閹? (CSID 1080 reset/RX/RDI),
 * 閹?.2 (tpg2 @0x93ff000 <-> MUX_SEL=3 <-> RX_CFG0=0x38000003). Offsets/values
 * are factual register data; the sequence is rewritten in C. 640x480 RAW10,
 * 4 lane. Every block is marked+synced so a bus hang on any MMIO write is
 * pinpointed on disk. Caller gates on confirmed TPG/CSID HW versions. */
static void
pc_tpg_stream_2a(vm_offset_t tpg2, vm_offset_t csid0, vm_offset_t vfe0)
{
	/* P6 diagnostic: dual sentinel + canary prefill. Every marker the
	 * offline verdict reads lives inside the 4 KiB head window, so a
	 * capture that only carries the head can still be judged. */
	pc_frame_prefill();

	/* ---- P2: CSID reset (閹?.1), bounded poll of INFO_RST_DONE ---- */
	pc_tpg_mark("P2: CSID reset begin");
	pc_wr(csid0, 0x188, 0x9u);        /* TOP_IRQ_CLEAR: RST_DONE|BUF_DONE */
	pc_wr(csid0, 0x184, 0x9u);        /* TOP_IRQ_MASK */
	pc_wr(csid0, 0x1a8, 0x10000u);    /* BUF_DONE_IRQ_CLEAR: VC0 */
	pc_wr(csid0, 0x1a4, 0x10000u);    /* BUF_DONE_IRQ_MASK: VC0 */
	pc_wr(csid0, 0x110, 0x1u);        /* IRQ_CMD: clear */
	pc_wr(csid0, 0x108, 0x11u);       /* RST_CFG: RST_LOCATION|RST_MODE */
	pc_tpg_mark("P2: about to issue CSID_RST_CMD");
	pc_wr(csid0, 0x10c, 0x5u);        /* RST_CMD: HW_RST|IRQ_RST */
	unsigned rst_done = 0;
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (pc_rd(csid0, 0x180) & 0x1u) { rst_done = 1; break; }
		pc_sleep(1);
	}
	printf("PANDORA TPG: P2 CSID reset rst_done=%u top_irq_status=%#x\n",
	    rst_done, pc_rd(csid0, 0x180));
	(void)pandora_log_sync();
	if (!rst_done) {
		pc_tpg_mark("P2: CSID reset TIMEOUT - aborting stream (no RDI)");
		return;
	}

	/* ---- P3: TPG v2.4.0 config (gen1 regs), separate aperture ---- */
	pc_tpg_mark("P3: TPG config begin");
	printf("PANDORA TPG: P3 TPG apertures tpg0=%#x tpg1=%#x tpg2=%#x rx_sel=%u\n",
	    PC_TPG0_PA, PC_TPG1_PA, PC_TPG2_PA,
	    (pc_rd(csid0, 0x880u) >> 28) & 3u);
	(void)pandora_log_sync();
	pc_wr(tpg2, PC_TPG_CTRL_CMD, PC_TPG_CMD_HW_RESET);  /* HW_RESET */
	pc_sleep(1);
	pc_wr(tpg2, 0x68, 0x0u);          /* VC_0_CFG0: 0 = continuous frames */
	pc_wr(tpg2, 0x6c, 0x12345678u);   /* VC_0_LSFR_SEED */
	pc_wr(tpg2, 0x70, 0x442u);        /* VC_0_HBI_CFG = 1090 */
	pc_wr(tpg2, 0x74, 0x30u);         /* VC_0_VBI_CFG = 48 */
	pc_wr(tpg2, 0x78, 0xa00u);        /* VC_0_COLOR_BARS_CFG */
	pc_wr(tpg2, 0x7c, 0x028001e0u);   /* DT_0_CFG_0: W=640 H=480 */
	pc_wr(tpg2, 0x80, 0x2bu);         /* DT_0_CFG_1: DATA_TYPE=RAW10 */
	pc_wr(tpg2, 0x84, 0x20000be8u);   /* DT_0_CFG_2: payload mode 8 */
	pc_wr(tpg2, PC_TPG_CTRL, PC_TPG_CTRL_4LANE_1VC); /* 4 lane, 1 VC */
	pc_tpg_mark("P3: TPG configured (TEST_EN deferred until RX/RDI/VFE ready)");
	pc_sleep(2);
	printf("PANDORA TPG: P3 TPG ctrl=%#x ctrl_cmd=%#x hw_status=%#x\n",
	    pc_rd(tpg2, PC_TPG_CTRL), pc_rd(tpg2, PC_TPG_CTRL_CMD), pc_rd(tpg2, 0x4));
	(void)pandora_log_sync();
	pc_sleep(5);
	printf("PANDORA TPG: P3 TPG cfg vc0=%#x dt0_cfg0=%#x dt0_cfg1=%#x dt0_cfg2=%#x hbi=%#x vbi=%#x bars=%#x hw_status=%#x\n",
	    pc_rd(tpg2, 0x68), pc_rd(tpg2, 0x7c), pc_rd(tpg2, 0x80), pc_rd(tpg2, 0x84),
	    pc_rd(tpg2, 0x70), pc_rd(tpg2, 0x74), pc_rd(tpg2, 0x78), pc_rd(tpg2, 0x4));
	(void)pandora_log_sync();

	/* ---- P4: CSID RX mux + RDI0 (CSID 1080 semantics, one aperture) ---- */
	pc_tpg_mark("P4: CSID RX/RDI begin");
	pc_wr(csid0, 0x880, PC_RX_CFG0_TPG_EN | PC_RX_CFG0_TPG_SEL(3) |
	    (0x3210u << 4) | 0x3u);     /* RX_CFG0: TPG2 mux, lane_assign, 4 lane */
	pc_wr(csid0, 0x884, 0x1u);      /* ECC correction (Android default) */
	pc_rx_cfg0_report(csid0, "P4");
	/* One canonical RDI0 aperture. 0x3080 is not a second instance on this
	 * generation: the old lite probe only raced the reset for up to 50 ms. */
	pc_wr(csid0, PC_RDI_CFG0(0), 0x002bf160u);   /* RDI_CFG0: RAW10 VC0 */
	if (pc_rd(csid0, PC_RDI_CFG0(0)) != 0x002bf160u) {
		printf("PANDORA TPG: P4 RDI_CFG0 latch FAILED rb=%#x\n",
		    pc_rd(csid0, PC_RDI_CFG0(0)));
		(void)pandora_log_sync();
		return;
	}
	pc_wr(csid0, PC_RDI_CFG1(0), 0x8000u);      /* PACKING_FORMAT_MIPI */
	pc_wr(csid0, 0x5498, 0x9u);                 /* PIX_STORE: MIN_HBI 4 | EN */
	pc_wr(csid0, PC_RDI_CTRL(0), 0x0u);         /* START_CMD: 0 = stop */
	pc_wr(csid0, PC_RDI_CFG0(0),
	    pc_rd(csid0, PC_RDI_CFG0(0)) | 0x80000000u); /* CFG0 EN */
	/* CAMSS_INIT_BUF_COUNT=2 address updates, each committed via RUP_SET */
	for (unsigned i = 0; i < 2; i++) {
		pc_wr(csid0, 0x118, 0x100u);  /* AUP_CMD: RDI0 */
		pc_wr(csid0, 0x11c, 0x1u);    /* RUP_AUP_CMD: RUP_SET */
	}
	pc_wr(csid0, 0x114, 0x100u);      /* RUP_CMD: RDI0 reg update */
	pc_wr(csid0, 0x11c, 0x1u);        /* RUP_AUP_CMD: RUP_SET */
	pc_tpg_mark("P4: about to start RDI0 (RDI_CTRL bit0 START_CMD=1)");
	pc_wr(csid0, PC_RDI_CTRL(0), PC_RDI_CTRL_START);
	pc_sleep(2);
	printf("PANDORA TPG: P4 RDI0 started cfg0=%#x ctrl=%#x rx_cfg0=%#x rx_irq=%#x\n",
	    pc_rd(csid0, PC_RDI_CFG0(0)), pc_rd(csid0, PC_RDI_CTRL(0)),
	    pc_rd(csid0, 0x880), pc_rd(csid0, 0x1b0));
	pc_rdi_irq_report(csid0, "P4");
	(void)pandora_log_sync();

	/* ---- P5: VFE0 write-master wm=0x17 (閹?), DMA dest = SMMU IOVA ----
	 * The CSID RDI buffer address is supplied by the VFE WM (2a had no
	 * destination, so no buf_done). BUS=0x1000, wm=0x17 -> 0x2Cxx. */
	pc_tpg_mark("P5: VFE0 WM config begin");
	pc_wr(vfe0, 0x1008, 0x7ffffffu);   /* WM_CGC_OVERRIDE */
	pc_wr(vfe0, 0x1128, 0x0u);         /* WM_TEST_BUS_CTRL */
	pc_wr(vfe0, 0x2c08, 0x5dcu);       /* WM_FRAME_INCR = (ALIGN(800,16)*480)>>8 */
	pc_wr(vfe0, 0x2c0c, 0xffffu);      /* WM_IMAGE_CFG_0 */
	pc_wr(vfe0, 0x2c14, 0xffffu);      /* WM_IMAGE_CFG_2 */
	pc_wr(vfe0, 0x2c18, 0x0u);         /* WM_PACKER_CFG */
	pc_wr(vfe0, 0x2c30, 0x0u);         /* IRQ_SUBSAMPLE_PERIOD */
	pc_wr(vfe0, 0x2c34, 0x1u);         /* IRQ_SUBSAMPLE_PATTERN */
	pc_wr(vfe0, 0x2c38, 0x0u);         /* FRAMEDROP_PERIOD (non-lite) */
	pc_wr(vfe0, 0x2c3c, 0x1u);         /* FRAMEDROP_PATTERN */
	pc_wr(vfe0, 0x2c60, 0x1u);         /* MMU_PREFETCH_CFG */
	pc_wr(vfe0, 0x2c64, 0xffffffffu);  /* MMU_PREFETCH_MAX_OFFSET */
	pc_wr(vfe0, 0x2c04, (uint32_t)(PC_CAM_IOVA >> 8)); /* IMAGE_ADDR = iova>>8 */
	pc_tpg_mark("P5: about to enable VFE WM (WM_CFG)");
	pc_wr(vfe0, 0x2c00, 0x10001u);     /* WM_CFG: EN bit0 | MODE bit16 */
	/* VFE reg_update forwards to CSID RUP (閹?.2): commit the address. */
	pc_wr(csid0, 0x114, 0x100u);       /* CSID_RUP_CMD: RDI0 */
	pc_wr(csid0, 0x11c, 0x1u);         /* CSID_RUP_AUP_CMD: RUP_SET */
	pc_sleep(2);
	printf("PANDORA TPG: P5 VFE WM wm_cfg=%#x image_addr=%#x frame_incr=%#x\n",
	    pc_rd(vfe0, 0x2c00), pc_rd(vfe0, 0x2c04), pc_rd(vfe0, 0x2c08));
	(void)pandora_log_sync();

	/* P5b: enable TPG last (v24 order: CSID RX/RDI + VFE WM ready before the
	 * source streams). Starting TPG before RDI config raced RDI_CFG0 access. */
	pc_tpg_mark("P5b: start TPG (CTRL_CMD TEST_EN) after RX/RDI/VFE ready");
	pc_wr(tpg2, 0x1f4, 0x10u);        /* CTRL_CMD: TEST_EN = start */
	pc_sleep(2);
	printf("PANDORA TPG: P5b TPG started ctrl=%#x ctrl_cmd=%#x hw_status=%#x\n",
	    pc_rd(tpg2, 0x64), pc_rd(tpg2, 0x1f4), pc_rd(tpg2, 0x4));
	(void)pandora_log_sync();

	/* ---- Observe: CSID BUF_DONE only. VFE on 1080 has no frame-done
	 * IRQ (vfe_isr() is a nop and vfe_halt() is empty), so nothing here
	 * may wait on a VFE completion event. RUP_DONE is observed only. */
	pc_tpg_mark("P5: polling CSID BUF_DONE (the only frame completion)");
	uint32_t buf_done = 0, rx_irq = 0, rdi_irq = 0;
	unsigned frames = 0, last_vc0 = 0;
	for (unsigned i = 0; i < 200; i++) {
		buf_done = pc_rd(csid0, 0x1a0);   /* BUF_DONE_IRQ_STATUS */
		unsigned vc0 = (buf_done & 0x10000u) ? 1u : 0u;
		if (vc0 && !last_vc0) {
			frames++;
			pc_wr(csid0, 0x1a8, 0x10000u); /* clear VC0 */
		}
		last_vc0 = vc0;
		rx_irq |= pc_rd(csid0, 0x1b0);     /* CSI2_RX_IRQ_STATUS */
		rdi_irq |= pc_rd(csid0, 0x224);    /* RDIN wrapper: RUP/SOF/EOF */
		pc_sleep(1);
	}
	printf("PANDORA TPG: P5 RESULT frames=%u buf_done=%#x rup_done=%u rx_irq=%#x rdi_irq=%#x top_irq=%#x\n",
	    frames, buf_done, (rdi_irq & PC_RDIN_RUP_DONE) ? 1u : 0u, rx_irq,
	    rdi_irq, pc_rd(csid0, 0x180));
	(void)pandora_log_sync();
	pc_tpg_mark(frames ? "P5: CSID observed BUF_DONE frame completions (PASS)"
	                   : "P5: NO BUF_DONE frame completion (FAIL - TPG TEST_EN/RX mux)");
	/* P6 judge: read back the 4 KiB head window (cache-invalidated) and
	 * print exactly what the offline verdict consumes: both sentinels,
	 * the canary and an FNV-1a hash over the window between them. */
	if (pc_frame_va) {
		volatile uint8_t *fb = (volatile uint8_t *)pc_frame_va;
		unsigned head_ok = 1, tail_ok = 1, canary_ok = 1, n_a5 = 0;
		uint32_t hash = 2166136261u;

		pc_dcache_invalidate(pc_frame_va, PC_CAM_FRAME_BYTES);
		for (unsigned i = 0; i < PC_SENT_BYTES; i++) {
			if (fb[i] != PC_SENT_HEAD_VAL)
				head_ok = 0;
			if (fb[PC_SENT_TAIL_OFF + i] != PC_SENT_TAIL_VAL)
				tail_ok = 0;
		}
		for (unsigned i = 0; i < PC_CANARY_BYTES; i++) {
			if (fb[PC_CANARY_OFF + i] !=
			    (uint8_t)(PC_CANARY_BASE + (i & 0x3fu)))
				canary_ok = 0;
		}
		for (unsigned i = 0; i < PC_CAM_FRAME_BYTES / 4u; i++) {
			if (((volatile uint32_t *)pc_frame_va)[i] == 0xa5a5a5a5u)
				n_a5++;
		}
		for (unsigned i = PC_CANARY_OFF + PC_CANARY_BYTES;
		    i < PC_SENT_TAIL_OFF; i++)
			hash = (hash ^ fb[i]) * 16777619u;
		/* 0557: BAD means the sentinel was overwritten, i.e. the DMA write
		 * happened; report that explicitly plus the bytes actually written
		 * and a 16-byte head sample (the offline verdict consumes it). */
		const unsigned total_words = PC_CAM_FRAME_BYTES / 4u;
		const unsigned used = (total_words - n_a5) * 4u;
		const int write_seen = !(head_ok && canary_ok && tail_ok && n_a5 == total_words);
		char hex[33];
		for (unsigned k = 0; k < 16; k++) {
			static const char digs[] = "0123456789abcdef";
			uint8_t v = fb[PC_CANARY_OFF + PC_CANARY_BYTES + k];
			hex[2 * k] = digs[v >> 4];
			hex[2 * k + 1] = digs[v & 0xfu];
		}
		hex[32] = 0;
		printf("PANDORA TPG: P6 window head=%s canary=%s tail=%s a5w=%u used=%u "
		    "write_seen=%d hash=%#x frame_va=%#llx head_hex=%s\n",
		    head_ok ? "intact" : "overwritten", canary_ok ? "intact" : "overwritten",
		    tail_ok ? "intact" : "overwritten", n_a5, used, write_seen, hash,
		    (unsigned long long)pc_frame_va, hex);
		(void)pandora_log_sync();
	}

	/* Graceful stop before the caller's power-down: drop RDI0 with the
	 * 1080 start/stop bit, then reset the TPG so no block streams while
	 * clocks/GDSCs are pulled. There is no halt/step bit to clear. */
	pc_tpg_mark("P5: stopping VFE WM + RDI0 + TPG before teardown");
	pc_wr(vfe0, 0x2c00, 0x0u);              /* VFE WM_CFG: disable */
	pc_wr(csid0, PC_RDI_CTRL(0), 0x0u);     /* START_CMD: 0 = stop */
	pc_wr(tpg2, PC_TPG_CTRL_CMD, PC_TPG_CMD_HW_RESET); /* TPG stream off */
	pc_sleep(1);
}

/* ---------------------------------------------------------------------------
 * CSIPHY0 real-sensor receive front-end (boot arg pandora_csiphy=1), slice A.
 * Brings up the wide sensor's CSI D-PHY (csiphy0 @ 0x9523000) on top of the
 * proven TPG clock/power tree, then reads back PHY status to verify the analog
 * front-end initializes without fault. Does NOT yet route real data into CSID
 * (slice B adds the CSID real RX mux + sensor stream-on + frame capture).
 *
 * Facts: mainline phy-qcom-mipi-csi2-3ph-dphy.c (lane_regs_x1e80100, 3ph ops) +
 * phy-qcom-mipi-csi2-core.c (power-on order); live base.dtb csiphy0 supplies
 * (csi-vdd-0p9 = pmh0110_i_l3 -> L3I_E0, csi-vdd-1p2 = pmh0110_d_l1 -> L1D_E0);
 * clk_camcc-kaanapali.c (csiphy0_clk branch 0x2001c, csi0phytimer 0x20018 /
 * RCG 0x20000). Wide link_freq ~1067.7 MHz (DT cphy_rx_clk_src 266.9 MHz = link/4),
 * timer 400 MHz -> settle_cnt 29. GPL-2.0 fact-only rewrite.
 * ------------------------------------------------------------------------- */
#define PC_CSIPHY0_PA      0x09523000u
#define PC_CSIPHY0_BYTES   0x2000u
#define PC_CPHY_CMN        0x1000u          /* common_regs_offset */
#define PC_CPHY_CTRL(n)    (PC_CPHY_CMN + 4u * (n))
#define PC_CPHY_STATUS(n)  (0x10b0u + 4u * (n))
/* CSIPHY 2.4.0 interleaves DPHY and CPHY lane-enable bits. The wide
 * sensor uses DPHY data positions 0/2/4/6 and clock position 7, as defined
 * by vendor cam_csiphy_dev.h; a contiguous five-bit mask is incorrect. */
#define PC_CSIPHY_V240_LANE_EN       0x1014u
#define PC_CSIPHY_V240_DPHY4_MASK    ((1u << 0) | (1u << 2) | (1u << 4) | \
                                    (1u << 6) | (1u << 7))
#define PC_CSIPHY_V240_IRQ_STATUS(n) (0x1138u + 4u * (n))
#define PC_CSIPHY_V240_IRQ_COUNT     11u
#define PC_CSIPHY_V240_CLK_EN_SEL    (1u << 2)
#define PC_CSIPHY0_CLK_CBCR    0x2001cu     /* csiphy0_clk branch */
#define PC_CSI0PHYTIMER_CBCR   0x20018u     /* csi0phytimer_clk branch */
#define PC_CSI0PHYTIMER_RCG    0x20000u     /* csi0phytimer_clk_src RCG */
#define PC_WIDE_LINK_FREQ      1067715244ull
#define PC_CPHY_TIMER_RATE     400000000u

extern int pandora_rpmh_arc(const char *, uint32_t);

static void
pc_csiphy_mark(const char *msg)
{
	printf("PANDORA CSIPHY: %s\n", msg);
	(void)pandora_log_sync();
}

/* settle_cnt per mainline phy_qcom_mipi_csi2_settle_cnt_calc (ps math). */
static unsigned
pc_csiphy_settle(uint64_t link_freq, uint32_t timer_rate)
{
	uint64_t ui_ps = 1000000000000ull / link_freq / 2;
	uint64_t settle_ps = 85000 + 6 * ui_ps;
	uint64_t timer_ps = 1000000000000ull / timer_rate;
	if (settle_ps / timer_ps < 6)
		return 0;
	return (unsigned)(settle_ps / timer_ps - 6);
}

/* ---------------------------------------------------------------------------
 * Slice B1: real sensor -> CSIPHY0 -> CSID real RX mux -> RDI0 input events.
 * Boot arg pandora_csiphy=2 runs slice A (PHY front-end up) and then this.
 * =1 keeps slice A byte-for-byte unchanged, so the single-variable A/B stays
 * intact and a negative result is attributable to B1 alone.
 *
 * Facts (CAMERA_L2_TPG_IMPL 閹?.2/閹?.3 + mainline camss-csid.c):
 *   RX_CFG0 real mux = PHY_NUM_SEL BIT(20) | lane_assign 0x3210 << 4 |
 *   (lane_cnt-1)=3 -> 0x00132103. No TPG_MUX_EN BIT(27) / TPG_MUX_SEL.
 *   RDI_CFG0 is resolution independent: 0x002BF160, enabled by readback |
 *   BIT(31). RDI_CFG1 = PACKING_FORMAT_MIPI BIT(15). Non-lite only:
 *   RDI_PIX_STORE_CFG0 = 9. RDIN IRQ @0x224: RUP_DONE BIT(23),
 *   INPUT_SOF BIT(12), INPUT_EOF BIT(9) -- SOF/EOF are input-side events and
 *   need no capture buffer, which is exactly what B1 asserts (VFE DMA is B2).
 *   Sensor: wide ovx10500u, CCI0 master1, slave 0x10, 8-bit data. The live DT
 *   has no mode node, so the real output size is latched in 0x034C..0x034F
 *   (16-bit big-endian pairs) and has to be measured on-device.
 *
 * Order: the source streams LAST (same rule that fixed the TPG RDI_CFG0 race):
 * replay the Android table, read the size back, return the sensor to standby,
 * arm CSID RX/RDI, then issue stream-on and poll.
 * ------------------------------------------------------------------------- */
#define PC_SLICEB_SLAVE    0x10u
#define PC_SLICEB_MASTER   1u
/* PC_RDIN_* moved to the shared camera block above: the TPG stream and the
 * real-sensor slice read the same RDIN wrapper IRQ. */

/* One 8-bit sensor register read through the verified timed read path. The
 * helper returns the data byte in *ret's value; errors are reported by the
 * helper itself and surface as ret != 0. */
static uint16_t
pc_sliceb_rd16(uint16_t reg, int *ret)
{
	uint16_t v = 0;

	*ret = pc_cci_read_reg16_timed(pc_cci[0], PC_SLICEB_MASTER,
	    PC_SLICEB_SLAVE, reg, &v);
	return v;
}

static uint8_t
pc_sliceb_rd8(uint16_t reg, int *ret)
{
	uint16_t v = 0;

	*ret = pc_cci_read_reg16_timed(pc_cci[0], PC_SLICEB_MASTER,
	    PC_SLICEB_SLAVE, reg, &v);
	return (uint8_t)(v & 0xffu);
}

static void
pc_sliceb_stream_on(int on)
{
	int ret = pc_cci_write_reg(pc_cci[0], PC_SLICEB_MASTER, PC_SLICEB_SLAVE,
	    0x0100u, on ? 1u : 0u, 1u);

	printf("PANDORA SLICEB: sensor 0x0100 stream %s ret=%d\n",
	    on ? "on" : "off", ret);
	(void)pandora_log_sync();
}

/* One CSID-1080 reset strobe (v24 camss-csid-1080.c csid_reset(): TOP_IRQ_CLEAR
 * /TOP_IRQ_MASK = INFO_RST_DONE|BUF_DONE, BUF_DONE clear/mask, IRQ_CMD clear,
 * RST_CFG = RST_LOCATION|RST_MODE, RST_CMD = SELECT_HW_RST|SELECT_IRQ_RST, then
 * INFO_RST_DONE in TOP_IRQ_STATUS). Shared by the arm path and the failure
 * discriminator so both instances run bit-identical code. */
static unsigned
pc_csid_reset_once(vm_offset_t csid)
{
	pc_wr(csid, 0x188, 0x9u);        /* TOP_IRQ_CLEAR: RST_DONE|BUF_DONE */
	pc_wr(csid, 0x184, 0x9u);        /* TOP_IRQ_MASK */
	pc_wr(csid, 0x1a8, 0x10000u);    /* BUF_DONE_IRQ_CLEAR: VC0 */
	pc_wr(csid, 0x1a4, 0x10000u);    /* BUF_DONE_IRQ_MASK: VC0 */
	pc_wr(csid, 0x110, 0x1u);        /* IRQ_CMD: clear */
	pc_wr(csid, 0x108, 0x11u);       /* RST_CFG */
	pc_wr(csid, 0x10c, 0x5u);        /* RST_CMD: HW_RST|IRQ_RST */
	for (unsigned i = 0; i < PC_POLL_STEPS; i++) {
		if (pc_rd(csid, 0x180) & 0x1u)
			return 1;
		pc_sleep(1);
	}
	return 0;
}

/* Arm CSID for one RX mux candidate: reset, RX_CFG0/1, RDI0 (payload-only,
 * resolution independent), 2x AUP + RUP, RDI_CTRL=1. Returns the RDI base that
 * latched, or 0 when the CSID reset never completed (then nothing was armed).
 * RX_CFG0 = (csiphy_id << PHY_NUM_SEL(20)) | (lane_assign << 4) | (lane_cnt-1)
 * per mainline camss-csid-gen2.c __csid_configure_rx, so csiphy0 contributes
 * NO bit20: the earlier 0x00132103 selected csiphy1 and could never see data. */
static uint32_t
pc_sliceb_arm(vm_offset_t csid0, uint32_t rx_cfg0)
{
	uint32_t rdi_base = PC_RDI_CFG0(0);
	unsigned rst_done = pc_csid_reset_once(csid0);

	printf("PANDORA SLICEB: CSID reset rst_done=%u top_irq=%#x\n",
	    rst_done, pc_rd(csid0, 0x180));
	(void)pandora_log_sync();
	if (!rst_done) {
		/* Discriminator: the identical sequence ACKs on CSID0 in the proven
		 * TPG runs (log-cam-p6diag-w41: rst_done=1 top_irq=0x1). If the
		 * failure follows the instance, the sequence is right and the block
		 * (power/CPAS routing) is the suspect; if every instance fails, the
		 * environment (clocks/GDSC) is. */
		static const struct { uint32_t pa; const char *name; } others[2] = {
			{ 0x09263000u, "csid1" }, { 0x09253000u, "csid0" } };

		for (unsigned i = 0; i < 2; i++) {
			vm_offset_t b = ml_io_map_unmappable(others[i].pa, 0x5e80u,
			    VM_WIMG_IO);

			if (!b) {
				printf("PANDORA SLICEB: %s map failed\n", others[i].name);
				continue;
			}
			printf("PANDORA SLICEB: %s id=%#x rst_done=%u top_irq=%#x\n",
			    others[i].name, pc_rd(b, 0x0), pc_csid_reset_once(b),
			    pc_rd(b, 0x180u));
		}
		(void)pandora_log_sync();
		return 0;
	}

	pc_wr(csid0, 0x880, rx_cfg0);     /* v86: keep bit24 CPHY; lane count lives in RX_CFG1 */
	pc_wr(csid0, 0x884, 0x1u);       /* v87: v86 0x2A killed SOF/EOF; back to v84 baseline */

	/* v58: Android overrides the CSID error policy. Its dmesg prints
	 *   part_fatal_err_mask 0x27fff000, fatal_err_mask 0x00000000
	 * so CPHY header/ECC errors are counted but never abort the path.
	 * cam_ife_csid_980_irq_reg_set gives the register trio
	 *   status 0x138, set 0x13c, mask 0x134
	 * and the vendor override helper mutates exactly the 0x134/0x13c
	 * software masks. The reset/default policy otherwise makes a single
	 * CPHY header CRC fatal, which is consistent with rx=0x10007077 and
	 * pkt=0 never advancing despite a locked PHY. Keep all policy bits
	 * non-fatal and mask the RX error IRQ line; SOF/EOF are read from the
	 * separate RDIN wrapper at 0x224. */
	pc_wr(csid0, 0x134u, 0x00000000u);   /* fatal error mask: none */
	pc_wr(csid0, 0x13cu, 0x27fff000u);   /* part-fatal: Android value */
	pc_wr(csid0, 0x1b4u, 0xffffffffu);   /* RX error IRQ mask (poll only) */

	/* CSID 1080: one canonical RDI0 aperture (CFG0 0x5480 / CTRL 0x5488).
	 * The former 0x3080 "lite" probe is not a second instance on this
	 * generation; it only delayed the arm by up to 50 ms. */
	for (unsigned try = 0; try < 50; try++) {
		pc_wr(csid0, PC_RDI_CFG0(0), 0x002bf160u);
		if (pc_rd(csid0, PC_RDI_CFG0(0)) == 0x002bf160u)
			break;
		pc_sleep(1);
	}
	pc_wr(csid0, PC_RDI_CFG0(0), 0x002bf160u);           /* RAW10 VC0 */
	/* v45: mainline camss-csid-gen3 writes PACKING_FORMAT_MIPI | PIX_STORE
	 * and drop/crop enables. The proven TPG path tolerated 0x8000 alone,
	 * but a real sensor needs PIX_STORE to commit payload; keep this run
	 * single-variable: 0x8000 only (v82 result kept). */
	pc_wr(csid0, PC_RDI_CFG1(0), 0x8000u);               /* PACKING_FORMAT_MIPI */
	pc_wr(csid0, 0x5498, 0x9u);                          /* PIX_STORE: MIN_HBI|EN */
	pc_wr(csid0, PC_RDI_CTRL(0), 0x0u);                  /* START_CMD: 0 = stop */
	pc_wr(csid0, PC_RDI_CFG0(0),
	    pc_rd(csid0, PC_RDI_CFG0(0)) | 0x80000000u);     /* CFG0 EN */
	for (unsigned i = 0; i < 4; i++) {   /* v82: CSID1080 CAMSS_INIT_BUF_COUNT=4 AUP */
		pc_wr(csid0, 0x118, 0x100u);   /* AUP_CMD: RDI0 */
		pc_wr(csid0, 0x11c, 0x1u);     /* RUP_AUP_CMD: RUP_SET */
	}
	pc_wr(csid0, 0x114, 0x100u);       /* RUP_CMD: RDI0 */
	pc_wr(csid0, 0x11c, 0x1u);         /* RUP_AUP_CMD: RUP_SET */
	pc_wr(csid0, PC_RDI_CTRL(0), PC_RDI_CTRL_START);     /* START_CMD: 1 = start */
	pc_sleep(2);
	printf("PANDORA SLICEB: RDI0 armed rx_cfg0=%#x rb=%#x/%#x cfg0=%#x "
	    "ctrl=%#x\n", rx_cfg0, pc_rd(csid0, 0x880u), pc_rd(csid0, 0x884u),
	    pc_rd(csid0, PC_RDI_CFG0(0)), pc_rd(csid0, PC_RDI_CTRL(0)));
	pc_rx_cfg0_report(csid0, "sliceb-arm");
	pc_rdi_irq_report(csid0, "sliceb-arm");
	(void)pandora_log_sync();
	return PC_RDI_CFG0(0);
}

/* Poll the input-side state for iters ms. CSID 1080 completion evidence is
 * BUF_DONE (VC0) only: VFE has no frame-done IRQ on this generation and
 * SOF/EOF are input-side boundary events, not frame completion. BUF_DONE is
 * cleared after every rising edge so the caller sees a count, not a level. */
static uint32_t
pc_sliceb_poll(vm_offset_t csid0, unsigned iters, uint32_t *rx_out,
    uint32_t *buf_out)
{
	uint32_t seen_rdi = 0, seen_rx = 0, seen_buf = 0;
	unsigned frames = 0, last_vc0 = 0;

	for (unsigned i = 0; i < iters; i++) {
		uint32_t buf = pc_rd(csid0, 0x1a0);
		unsigned vc0 = (buf & 0x10000u) ? 1u : 0u;

		if (vc0) {
			seen_buf |= buf;
			if (!last_vc0) {
				frames++;
				pc_wr(csid0, 0x1a8, 0x10000u); /* clear VC0 */
			}
		}
		last_vc0 = vc0;
		seen_rdi |= pc_rd(csid0, PC_RDIN_IRQ(0));
		seen_rx |= pc_rd(csid0, 0x1b0);
		pc_sleep(1);
	}
	if (buf_out)
		*buf_out = seen_buf;
	if (rx_out)
		*rx_out = seen_rx;
	printf("PANDORA SLICEB: poll frames=%u buf=%#x rdin=%#x rx=%#x rup=%u\n",
	    frames, seen_buf, seen_rdi, seen_rx,
	    (seen_rdi & PC_RDIN_RUP_DONE) ? 1u : 0u);
	(void)pandora_log_sync();
	return seen_rdi;
}

/* Diagnostic mode (pandora_csiphy=4): locate the dead stage when no SOF/EOF
 * appears. Read-only probes inside already powered domains:
 *   - BDISTMCLKCC MCLK branch: RCG CMD bit31 (root status, hw-driven) +
 *     CBCR bit0 (enable) / bit31 (CLK_OFF status)
 *   - sensor 0x0100/0x0300/0x0301/0x0304/0x0305/0x3208 before the table, after
 *     the table, and after stream-on (does the replay actually change it?)
 *   - CSIPHY common CTRL/STATUS + lane0 state
 *   - CSID RX/RDIN IRQ with no CSID arm, so only the source can produce events
 * Every line is synced, so the last stage reached survives a later fault. */
static void
pc_sliceb_diag(void)
{
	static const uint32_t mclk_cmd[] = { 0x4000u, 0x4038u, 0x4054u, 0x4070u };
	static const uint32_t mclk_cbcr[] = { 0x4018u, 0x4050u, 0x406cu, 0x4088u };
	static const uint16_t regs[] = { 0x0100u, 0x0300u, 0x0301u, 0x0304u, 0x0305u, 0x3208u };
	uint8_t pre[6], post[6], on[6];
	vm_offset_t csid0;
	int ret;

	pc_csiphy_mark("diag start: map CSID0 + sensor bus");
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	for (unsigned n = 0; n < 3; n++)
		pc_cci[n] = ml_io_map_unmappable(PC_CCI_PA(n), 0x1000u, VM_WIMG_IO);
	if (!csid0 || !pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_csiphy0_va) {
		printf("PANDORA SLICEB: diag map failed csid0=%#llx bdistm=%#llx tlmm=%#llx "
		    "cci0=%#llx phy=%#llx\n", (unsigned long long)csid0,
		    (unsigned long long)pc_bdistm, (unsigned long long)pc_tlmm,
		    (unsigned long long)pc_cci[0], (unsigned long long)pc_csiphy0_va);
		(void)pandora_log_sync();
		return;
	}

	(void)pc_sensor_power_up();
	pc_sleep(20);
	for (unsigned i = 0; i < 4; i++) {
		uint32_t cmd = pc_rd(pc_bdistm, mclk_cmd[i]);
		uint32_t cfg = pc_rd(pc_bdistm, mclk_cmd[i] + 4);
		uint32_t cbcr = pc_rd(pc_bdistm, mclk_cbcr[i]);
		printf("PANDORA SLICEB: mclk[%u] cmd=%#x root_off=%u cfg=%#x cbcr=%#x "
		    "clk_off=%u\n", i, cmd, cmd >> 31, cfg, cbcr, cbcr >> 31);
	}
	(void)pandora_log_sync();

	for (unsigned i = 0; i < 6; i++)
		pre[i] = pc_sliceb_rd8(regs[i], &ret);
	printf("PANDORA SLICEB: sensor pre-table 0100=%#x 0300=%#x 0301=%#x 0304=%#x "
	    "0305=%#x 3208=%#x\n", pre[0], pre[1], pre[2], pre[3], pre[4], pre[5]);
	(void)pandora_log_sync();

	pc_csiphy_mark("diag: replay wide table");
	pc_sensor_apply_tbl(pc_wide_tbl, pc_wide_tbl_n, PC_SLICEB_MASTER,
	    PC_SLICEB_SLAVE, 1u, 0u, "wide-diag");
	for (unsigned i = 0; i < 6; i++)
		post[i] = pc_sliceb_rd8(regs[i], &ret);
	printf("PANDORA SLICEB: sensor post-table 0100=%#x 0300=%#x 0301=%#x 0304=%#x "
	    "0305=%#x 3208=%#x\n", post[0], post[1], post[2], post[3], post[4], post[5]);
	(void)pandora_log_sync();

	pc_csiphy_mark("diag: stream on + read sensor/PHY/CSID");
	pc_sliceb_stream_on(1);
	pc_sleep(30);
	for (unsigned i = 0; i < 6; i++)
		on[i] = pc_sliceb_rd8(regs[i], &ret);
	printf("PANDORA SLICEB: sensor stream-on 0100=%#x 0300=%#x 0301=%#x 0304=%#x "
	    "0305=%#x 3208=%#x\n", on[0], on[1], on[2], on[3], on[4], on[5]);
	pc_csiphy_mark("diag: PHY + CSID status");
	printf("PANDORA SLICEB: phy CTRL0=%#x CTRL5=%#x CTRL6=%#x CTRL7=%#x "
	    "STATUS0=%#x STATUS1=%#x STATUS2=%#x STATUS3=%#x\n",
	    pc_rd(pc_csiphy0_va, PC_CPHY_CTRL(0)),
	    pc_rd(pc_csiphy0_va, PC_CPHY_CTRL(5)),
	    pc_rd(pc_csiphy0_va, PC_CPHY_CTRL(6)),
	    pc_rd(pc_csiphy0_va, PC_CPHY_CTRL(7)),
	    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(0)),
	    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(1)),
	    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(2)),
	    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(3)));
	printf("PANDORA SLICEB: lane0 ctrl0=%#x settle=%#x ctrl4=%#x | csid rx_irq=%#x "
	    "rdin=%#x top_irq=%#x\n", pc_rd(pc_csiphy0_va, 0x00),
	    pc_rd(pc_csiphy0_va, 0x08), pc_rd(pc_csiphy0_va, 0x10),
	    pc_rd(csid0, 0x1b0), pc_rd(csid0, 0x224), pc_rd(csid0, 0x180));
	(void)pandora_log_sync();
	pc_sliceb_stream_on(0);
	pc_csiphy_mark("diag done (no stream left on)");
}

/* Write-path probe (pandora_csiphy=5). The v3 diagnostics showed identical
 * sensor registers before and after the 6944-entry replay: the CCI writes are
 * ACKed but change nothing. pc_cci_write_reg() waits on the REPORT bit only and
 * never inspects the NACK bit, so a NACKed write is counted as applied. This
 * does a few controlled writes of 0x0100 (8-bit vs 16-bit data) plus a safe
 * rewrite of 0x0301 with its own read-back value, and prints the raw IRQ
 * status, so one boot separates "no data" from "NACKed writes". No table. */
static void
pc_sliceb_wprobe(uint16_t reg, uint16_t val, unsigned bytes, const char *tag)
{
	uint32_t irq, cur;
	int ret = pc_cci_write_reg(pc_cci[0], PC_SLICEB_MASTER, PC_SLICEB_SLAVE,
	    reg, val, bytes);

	/* The wait clears the REPORT bit, so use the status captured inside the
	 * wait loop (pc_cci_last_irq) and also report CUR_WORD_CNT, which proves
	 * the queue actually drained. */
	irq = pc_cci_last_irq;
	cur = pc_rd(pc_cci[0], PC_CCI_Qn_CUR_WORD_CNT(PC_SLICEB_MASTER, 0));
	printf("PANDORA SLICEB: wprobe %s reg=%#x val=%#x bytes=%u ret=%d irq=%#x "
	    "rep=%u nack=%u cur=%u\n", tag, reg, val, bytes, ret, irq,
	    (irq >> (4u + PC_SLICEB_MASTER * 12u)) & 1u,
	    (irq >> (27u + PC_SLICEB_MASTER * 2u)) & 1u, cur);
	(void)pandora_log_sync();
}

static void
pc_sliceb_wtest(void)
{
	int ret = 0;
	uint8_t v;

	pc_csiphy_mark("wtest start: map sensor bus");
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc) {
		printf("PANDORA SLICEB: wtest map failed\n");
		(void)pandora_log_sync();
		return;
	}
	(void)pc_sensor_power_up();
	pc_sleep(20);

	v = pc_sliceb_rd8(0x0100u, &ret);
	printf("PANDORA SLICEB: wtest 0x0100 before=%#x ret=%d\n", v, ret);
	pc_sliceb_wprobe(0x0100u, 0x0001u, 1u, "8bit-on");
	pc_sleep(50);
	v = pc_sliceb_rd8(0x0100u, &ret);
	printf("PANDORA SLICEB: wtest 0x0100 after8bit-on=%#x ret=%d\n", v, ret);
	pc_sliceb_wprobe(0x0100u, 0x0000u, 1u, "8bit-off");
	pc_sleep(10);
	pc_sliceb_wprobe(0x0100u, 0x0001u, 2u, "16bit-on");
	pc_sleep(50);
	v = pc_sliceb_rd8(0x0100u, &ret);
	printf("PANDORA SLICEB: wtest 0x0100 after16bit-on=%#x ret=%d\n", v, ret);
	pc_sliceb_wprobe(0x0100u, 0x0000u, 2u, "16bit-off");

	v = pc_sliceb_rd8(0x0301u, &ret);
	printf("PANDORA SLICEB: wtest 0x0301 before=%#x ret=%d\n", v, ret);
	pc_sliceb_wprobe(0x0301u, (uint16_t)v, 2u, "16bit-rewrite-same");
	v = pc_sliceb_rd8(0x0301u, &ret);
	printf("PANDORA SLICEB: wtest 0x0301 after=%#x ret=%d\n", v, ret);
	pc_csiphy_mark("wtest done (sensor left in standby)");
}

/* Reset-effect probe (pandora_csiphy=6): "write ACKed but inert" and "readback
 * unreliable" look identical until a write has an observable side effect.
 * 0x0103 is the sensor software-reset register; a real write clears the PLL
 * registers (0x0301 read 0x40), while the chip ID must survive the reset. */
static void
pc_sliceb_rtest(void)
{
	int ret = 0;
	uint8_t id0, pll0, rst0, id1, pll1, rst1;

	pc_csiphy_mark("rtest start: map sensor bus");
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc) {
		printf("PANDORA SLICEB: rtest map failed\n");
		(void)pandora_log_sync();
		return;
	}
	(void)pc_sensor_power_up();
	pc_sleep(20);

	id0 = pc_sliceb_rd8(0x300au, &ret);
	pll0 = pc_sliceb_rd8(0x0301u, &ret);
	rst0 = pc_sliceb_rd8(0x0103u, &ret);
	printf("PANDORA SLICEB: rtest before id=%#x pll=%#x rst=%#x\n", id0, pll0, rst0);
	pc_sliceb_wprobe(0x0103u, 0x0001u, 1u, "reset-8bit");
	pc_sleep(100);
	id1 = pc_sliceb_rd8(0x300au, &ret);
	pll1 = pc_sliceb_rd8(0x0301u, &ret);
	rst1 = pc_sliceb_rd8(0x0103u, &ret);
	printf("PANDORA SLICEB: rtest after id=%#x pll=%#x rst=%#x id_changed=%u "
	    "pll_changed=%u\n", id1, pll1, rst1, id0 != id1, pll0 != pll1);
	pc_csiphy_mark("rtest done (verdict: pll_changed=1 means writes reach the sensor)");
}

/* Register-write judge probe (pandora_csiphy=7). The 0x0103 reset probe cannot
 * distinguish "reset happened" from "write inert" because 0x0301 may default to
 * 0x40. This writes ordinary RW registers with a distinctive value and reads
 * them back, prints the GPIO state of the MCLK pad (89) and the wide reset pad
 * (106), and (via wprobe) reports the full CCI IRQ word plus CUR_WORD_CNT. */
static void
pc_sliceb_ghtest(void)
{
	int ret = 0;
	uint8_t v;

	pc_csiphy_mark("ghtest start: map sensor bus");
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc) {
		printf("PANDORA SLICEB: ghtest map failed\n");
		(void)pandora_log_sync();
		return;
	}
	(void)pc_sensor_power_up();
	pc_sleep(20);
	printf("PANDORA SLICEB: gpio89(mclk) ctl=%#x io=%#x | gpio106(wide rst) "
	    "ctl=%#x io=%#x\n", pc_rd(pc_tlmm, PC_GPIO(89)),
	    pc_rd(pc_tlmm, PC_GPIO(89) + 4), pc_rd(pc_tlmm, PC_GPIO(106)),
	    pc_rd(pc_tlmm, PC_GPIO(106) + 4));
	(void)pandora_log_sync();

	v = pc_sliceb_rd8(0x0300u, &ret);
	printf("PANDORA SLICEB: ghtest 0x0300 before=%#x\n", v);
	pc_sliceb_wprobe(0x0300u, 0x0077u, 1u, "0300=0x77");
	pc_sleep(10);
	v = pc_sliceb_rd8(0x0300u, &ret);
	printf("PANDORA SLICEB: ghtest 0x0300 after=%#x\n", v);

	v = pc_sliceb_rd8(0x3208u, &ret);
	printf("PANDORA SLICEB: ghtest 0x3208 before=%#x\n", v);
	pc_sliceb_wprobe(0x3208u, 0x0001u, 1u, "3208=1");
	pc_sleep(10);
	v = pc_sliceb_rd8(0x3208u, &ret);
	printf("PANDORA SLICEB: ghtest 0x3208 after=%#x\n", v);
	pc_sliceb_wprobe(0x3208u, 0x0000u, 1u, "3208=0");
	pc_csiphy_mark("ghtest done");
}

/* Settle/timer sweep (pandora_csiphy=8). The sensor now streams, but CSID sees
 * nothing. The D-PHY HS settle time is derived from the link frequency, and the
 * driver currently assumes timer=400 MHz -> settle=29 (link 1067.7 MHz). The
 * mainline PHY instead clocks the timer at link/4 (~266.9 MHz) and would use
 * settle 17. This prints the two RCG configs and then retimes only the settle
 * registers (lane array type==1) across a small sweep, re-arming CSID and
 * polling SOF/EOF for each value. Everything else (lane enables, mux, RDI) is
 * identical, so a hit is attributable to the settle value alone. */
static void
pc_sliceb_stest(void)
{
	static const unsigned cand[] = { 12u, 17u, 20u, 23u, 26u, 29u, 32u };
	vm_offset_t csid0;
	uint32_t seen_rdi;

	pc_csiphy_mark("stest start: map sensor bus + CSID");
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!csid0 || !pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc ||
	    !pc_csiphy0_va) {
		printf("PANDORA SLICEB: stest map failed\n");
		(void)pandora_log_sync();
		return;
	}
	printf("PANDORA SLICEB: cphy_rx cmd=%#x cfg=%#x | phytimer cmd=%#x cfg=%#x\n",
	    pc_rd(pc_camcc, 0x21064u), pc_rd(pc_camcc, 0x21068u),
	    pc_rd(pc_camcc, 0x20000u), pc_rd(pc_camcc, 0x20004u));
	(void)pandora_log_sync();

	(void)pc_sensor_power_up();
	pc_sleep(20);
	pc_csiphy_mark("stest: replay wide table");
	pc_sensor_apply_tbl(pc_wide_tbl, pc_wide_tbl_n, PC_SLICEB_MASTER,
	    PC_SLICEB_SLAVE, 1u, 0u, "wide-stest");
	pc_sliceb_stream_on(0);
	pc_sleep(2);

	for (unsigned c = 0; c < (unsigned)(sizeof(cand) / sizeof(cand[0])); c++) {
		/* Retime only the settle registers; nothing else changes. */
		for (unsigned i = 0; i < PC_CSIPHY_LANE_REGS_N; i++) {
			const struct pc_csiphy_lane_reg *r = &pc_csiphy_lane_regs_x1e80100[i];
			if (r->type == 1)
				pc_wr(pc_csiphy0_va, r->addr, cand[c] & 0xffu);
		}
		uint32_t base = pc_sliceb_arm(csid0, 0x00032103u);
		seen_rdi = 0;
		if (base) {
			pc_sliceb_stream_on(1);
			seen_rdi = pc_sliceb_poll(csid0, 500, NULL, NULL);
			pc_sliceb_stream_on(0);
		}
		printf("PANDORA SLICEB: settle[%u]=%u lane0=%#x rdi=%#x sof=%u eof=%u arm=%#x\n",
		    c, cand[c], pc_rd(pc_csiphy0_va, 0x08), seen_rdi,
		    (seen_rdi & PC_RDIN_INPUT_SOF) ? 1u : 0u,
		    (seen_rdi & PC_RDIN_INPUT_EOF) ? 1u : 0u, base);
		(void)pandora_log_sync();
		if (seen_rdi & (PC_RDIN_INPUT_SOF | PC_RDIN_INPUT_EOF))
			break;
	}
	pc_csiphy_mark("stest done (sensor left in standby)");
}

/* Timer-rate probe (pandora_csiphy=9). The settle sweep at the driver's fixed
 * timer (400 MHz) changed nothing, so retime the PHY timer to the rate mainline
 * derives from the link: link/4 = 266.7 MHz. CAMCC RCG cfg layout is
 * BIT(20) | sel<<8 | hid, with div = (hid+1)/2, so PLL0_MAIN/4.5 is
 * 0x00100108. Then re-run a short settle sweep (17 is the value mainline would
 * compute at this timer). */
static void
pc_sliceb_ttest(void)
{
	static const unsigned cand[] = { 14u, 17u, 20u };
	vm_offset_t csid0;
	uint32_t seen_rdi, cmd;

	pc_csiphy_mark("ttest start: map sensor bus + CSID");
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!csid0 || !pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc ||
	    !pc_csiphy0_va) {
		printf("PANDORA SLICEB: ttest map failed\n");
		(void)pandora_log_sync();
		return;
	}
	printf("PANDORA SLICEB: ttest timer before cmd=%#x cfg=%#x\n",
	    pc_rd(pc_camcc, PC_CSI0PHYTIMER_RCG),
	    pc_rd(pc_camcc, PC_CSI0PHYTIMER_RCG + 4));
	pc_wr(pc_camcc, PC_CSI0PHYTIMER_RCG + 4, 0x00100108u);	/* /4.5 = 266.7 MHz */
	cmd = pc_rd(pc_camcc, PC_CSI0PHYTIMER_RCG);
	pc_wr(pc_camcc, PC_CSI0PHYTIMER_RCG, (cmd & ~0x80000000u) | 0x1u);
	for (unsigned i = 0; i < 50; i++) {
		if (!(pc_rd(pc_camcc, PC_CSI0PHYTIMER_RCG) & 0x1u))
			break;
		pc_sleep(1);
	}
	printf("PANDORA SLICEB: ttest timer after cmd=%#x cfg=%#x\n",
	    pc_rd(pc_camcc, PC_CSI0PHYTIMER_RCG),
	    pc_rd(pc_camcc, PC_CSI0PHYTIMER_RCG + 4));
	(void)pandora_log_sync();

	(void)pc_sensor_power_up();
	pc_sleep(20);
	pc_sensor_apply_tbl(pc_wide_tbl, pc_wide_tbl_n, PC_SLICEB_MASTER,
	    PC_SLICEB_SLAVE, 1u, 0u, "wide-ttest");
	pc_sliceb_stream_on(0);
	pc_sleep(2);

	for (unsigned c = 0; c < (unsigned)(sizeof(cand) / sizeof(cand[0])); c++) {
		for (unsigned i = 0; i < PC_CSIPHY_LANE_REGS_N; i++) {
			const struct pc_csiphy_lane_reg *r = &pc_csiphy_lane_regs_x1e80100[i];
			if (r->type == 1)
				pc_wr(pc_csiphy0_va, r->addr, cand[c] & 0xffu);
		}
		uint32_t base = pc_sliceb_arm(csid0, 0x00032103u);
		seen_rdi = 0;
		if (base) {
			pc_sliceb_stream_on(1);
			seen_rdi = pc_sliceb_poll(csid0, 800, NULL, NULL);
			pc_sliceb_stream_on(0);
		}
		printf("PANDORA SLICEB: ttest settle=%u lane0=%#x rdi=%#x sof=%u eof=%u arm=%#x\n",
		    cand[c], pc_rd(pc_csiphy0_va, 0x08), seen_rdi,
		    (seen_rdi & PC_RDIN_INPUT_SOF) ? 1u : 0u,
		    (seen_rdi & PC_RDIN_INPUT_EOF) ? 1u : 0u, base);
		(void)pandora_log_sync();
		if (seen_rdi & (PC_RDIN_INPUT_SOF | PC_RDIN_INPUT_EOF))
			break;
	}
	pc_csiphy_mark("ttest done (sensor left in standby)");
}

/* Lane/clock status probe (pandora_csiphy=10). Read-only while the sensor is
 * streaming: dump the CSIPHY common STATUS0..15, CTRL0..10, and per-lane
 * ctrl0/1/settle/3/4/5 for all four data lanes, then re-read STATUS0..3 after
 * 200 ms. Purpose: decide whether any clock/data lane reaches HS at all, and
 * decode CTRL7 (readback 0x7a, mainline writes 0x02). No writes occur. */
static void
pc_sliceb_ltest(void)
{
	pc_csiphy_mark("ltest start: map sensor bus + PHY status");
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc || !pc_csiphy0_va) {
		printf("PANDORA SLICEB: ltest map failed\n");
		(void)pandora_log_sync();
		return;
	}
	(void)pc_sensor_power_up();
	pc_sleep(20);
	pc_sensor_apply_tbl(pc_wide_tbl, pc_wide_tbl_n, PC_SLICEB_MASTER,
	    PC_SLICEB_SLAVE, 1u, 0u, "wide-ltest");
	pc_sliceb_stream_on(1);
	pc_sleep(100);

	for (unsigned n = 0; n < 16; n += 4) {
		printf("PANDORA SLICEB: ltest STATUS%u..%u = %#x %#x %#x %#x\n",
		    n, n + 3, pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(n)),
		    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(n + 1)),
		    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(n + 2)),
		    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(n + 3)));
	}
	for (unsigned n = 0; n <= 10; n++) {
		printf("PANDORA SLICEB: ltest CTRL%u=%#x\n", n,
		    pc_rd(pc_csiphy0_va, PC_CPHY_CTRL(n)));
	}
	for (unsigned lane = 0; lane < 4; lane++) {
		uint32_t b = 0x400u * lane;
		printf("PANDORA SLICEB: ltest LN%u ctrl0=%#x ctrl1=%#x settle=%#x "
		    "ctrl3=%#x ctrl4=%#x ctrl5=%#x\n", lane,
		    pc_rd(pc_csiphy0_va, b + 0x00), pc_rd(pc_csiphy0_va, b + 0x04),
		    pc_rd(pc_csiphy0_va, b + 0x08), pc_rd(pc_csiphy0_va, b + 0x0c),
		    pc_rd(pc_csiphy0_va, b + 0x10), pc_rd(pc_csiphy0_va, b + 0x14));
	}
	(void)pandora_log_sync();
	pc_sleep(200);
	printf("PANDORA SLICEB: ltest STATUS0..3 after200ms = %#x %#x %#x %#x\n",
	    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(0)),
	    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(1)),
	    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(2)),
	    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(3)));
	(void)pandora_log_sync();
	pc_sliceb_stream_on(0);
	pc_csiphy_mark("ltest done (sensor left in standby)");
}

/* Partial replay + stream (pandora_csiphy=11). The captured wide table is an
 * Android session dump (14376 entries, ~7432 of them 0xFFFF artifacts); the
 * first stream-on entry is at index 9720 and thousands of entries follow it,
 * so a full replay ends in whatever state the last entries leave. This replays
 * only the configuration up to (but not including) the first 0x0100=1, then
 * arms CSID, then streams 闁?the "source last" order 闁?and polls for SOF/EOF. */
static unsigned
pc_sliceb_replay_cfg(const char *name)
{
	unsigned applied = 0, fails = 0;

	for (unsigned i = 0; i < pc_wide_tbl_n; i++) {
		const struct pc_init_reg *e = &pc_wide_tbl[i];
		if (e->reg == 0xffffu)
			continue;
		if (e->reg == 0x0100u && e->val == 1u) {
			printf("PANDORA SLICEB: %s stop before first stream-on at index %u "
			    "(applied=%u fails=%u)\n", name, i, applied, fails);
			(void)pandora_log_sync();
			return applied;
		}
		unsigned w = e->width ? e->width : 1u;
		int ret = pc_cci_write_reg(pc_cci[0], PC_SLICEB_MASTER, PC_SLICEB_SLAVE,
		    e->reg, e->val, w);
		if (ret) {
			fails++;
			if (fails <= 5)
				printf("PANDORA SLICEB: %s[%u] reg=%#x FAIL ret=%d\n",
				    name, i, e->reg, ret);
		} else {
			applied++;
		}
	}
	printf("PANDORA SLICEB: %s no stream-on entry applied=%u fails=%u\n",
	    name, applied, fails);
	return applied;
}

static void
pc_sliceb_utest(void)
{
	vm_offset_t csid0;
	uint32_t seen_rdi = 0;
	int ret = 0;
	uint8_t v;

	pc_csiphy_mark("utest start: map sensor bus + CSID");
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!csid0 || !pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc ||
	    !pc_csiphy0_va) {
		printf("PANDORA SLICEB: utest map failed\n");
		(void)pandora_log_sync();
		return;
	}
	(void)pc_sensor_power_up();
	pc_sleep(20);
	(void)pc_sliceb_replay_cfg("wide-utest");
	v = pc_sliceb_rd8(0x0100u, &ret);
	printf("PANDORA SLICEB: utest before stream 0x0100=%#x\n", v);
	uint32_t base = pc_sliceb_arm(csid0, 0x00032103u);
	if (base) {
		pc_sliceb_stream_on(1);
		pc_sleep(30);
		v = pc_sliceb_rd8(0x0100u, &ret);
		printf("PANDORA SLICEB: utest after stream 0x0100=%#x\n", v);
		seen_rdi = pc_sliceb_poll(csid0, 800, NULL, NULL);
	}
	printf("PANDORA SLICEB: utest RESULT rdi=%#x sof=%u eof=%u arm=%#x\n",
	    seen_rdi, (seen_rdi & PC_RDIN_INPUT_SOF) ? 1u : 0u,
	    (seen_rdi & PC_RDIN_INPUT_EOF) ? 1u : 0u, base);
	(void)pandora_log_sync();
	pc_sliceb_stream_on(0);
	pc_csiphy_mark("utest done (sensor left in standby)");
}

/* PHY re-arm timing probe (pandora_csiphy=12). Slice A enables the PHY lanes
 * long before any clock exists on the wire; a D-PHY that is enabled into a dead
 * lane may sit in a stop state and never re-enter HS when the source appears.
 * This replays the config, arms CSID, then performs a full PHY reset + lane
 * enable (same sequence/keys as slice A) immediately BEFORE stream-on, so the
 * clock lane transitions from LP-11 to HS with the receiver already listening. */
static void
pc_sliceb_hwreset(void)
{
	vm_offset_t csid0;
	uint32_t seen_rdi = 0;
	unsigned settle;

	pc_csiphy_mark("hwreset start: map sensor bus + CSID");
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!csid0 || !pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc ||
	    !pc_csiphy0_va) {
		printf("PANDORA SLICEB: hwreset map failed\n");
		(void)pandora_log_sync();
		return;
	}
	(void)pc_sensor_power_up();
	pc_sleep(20);
	(void)pc_sliceb_replay_cfg("wide-hwreset");
	uint32_t base = pc_sliceb_arm(csid0, 0x00032103u);

	settle = pc_csiphy_settle(PC_WIDE_LINK_FREQ, PC_CPHY_TIMER_RATE);
	pc_csiphy_mark("hwreset: PHY reset + lanes_enable immediately before stream-on");
	pc_wr(pc_csiphy0_va, PC_CPHY_CTRL(0), 1u);
	pc_sleep(8);
	pc_wr(pc_csiphy0_va, PC_CPHY_CTRL(0), 0u);
	pc_sleep(1);
	pc_wr(pc_csiphy0_va, PC_CPHY_CTRL(5), 0xD5u);
	pc_wr(pc_csiphy0_va, PC_CPHY_CTRL(6), 1u);
	pc_wr(pc_csiphy0_va, PC_CPHY_CTRL(7), 2u);
	pc_wr(pc_csiphy0_va, PC_CPHY_CTRL(0), 0u);
	for (unsigned i = 0; i < PC_CSIPHY_LANE_REGS_N; i++) {
		const struct pc_csiphy_lane_reg *r = &pc_csiphy_lane_regs_x1e80100[i];
		if (r->type == 2)
			continue;
		uint32_t val = (r->type == 1) ? (settle & 0xffu) : r->val;
		pc_wr(pc_csiphy0_va, r->addr, val);
		if (r->delay_us)
			delay(r->delay_us);
	}
	for (unsigned n = 11; n <= 21; n++)
		pc_wr(pc_csiphy0_va, PC_CPHY_CTRL(n), 0u);
	(void)pandora_log_sync();

	if (base) {
		pc_sliceb_stream_on(1);
		pc_sleep(30);
		{
			int rr = 0;
			printf("PANDORA SLICEB: p4test sensor 0100=%#x 0000=%#x "
			    "0300=%#x 0305=%#x 4600=%#x 4800=%#x\n",
			    pc_sliceb_rd8(0x0100u, &rr),
			    pc_sliceb_rd8(0x0000u, &rr),
			    pc_sliceb_rd8(0x0300u, &rr),
			    pc_sliceb_rd8(0x0305u, &rr),
			    pc_sliceb_rd8(0x4600u, &rr),
			    pc_sliceb_rd8(0x4800u, &rr));
			(void)pandora_log_sync();
		}
		seen_rdi = pc_sliceb_poll(csid0, 800, NULL, NULL);
	}
	printf("PANDORA SLICEB: hwreset RESULT rdi=%#x sof=%u eof=%u arm=%#x "
	    "ctrl7=%#x status0=%#x\n", seen_rdi,
	    (seen_rdi & PC_RDIN_INPUT_SOF) ? 1u : 0u,
	    (seen_rdi & PC_RDIN_INPUT_EOF) ? 1u : 0u, base,
	    pc_rd(pc_csiphy0_va, PC_CPHY_CTRL(7)),
	    pc_rd(pc_csiphy0_va, PC_CPHY_STATUS(0)));
	(void)pandora_log_sync();
	pc_sliceb_stream_on(0);
	pc_csiphy_mark("hwreset done (sensor left in standby)");
}

/* Clock-fix probe (pandora_csiphy=13). Android's live clk_summary, captured on
 * the vendor camera with csiphy0 active, reports:
 *   cam_cc_csi0phytimer_clk_src = 400.000 MHz  (our 400 MHz is right)
 *   cam_cc_cphy_rx_clk_src      = 266.667 MHz  (we program 400 MHz -> wrong)
 *   cam_cc_csid_clk_src         = 266.667 MHz  (we program 400 MHz -> wrong)
 *   cam_cc_csiphy0_clk          = 266.667 MHz
 * This retimes cphy_rx (RCG 0x21064) and csid (RCG 0x212a4) to PLL0_MAIN/4.5
 * (cfg 0x00100108) and then runs the slice-B1 sequence: replay up to the first
 * stream-on, arm CSID, stream, poll. */
static void
pc_sliceb_ctest(void)
{
	static const uint32_t rcgs[] = { 0x21064u, 0x212a4u };
	vm_offset_t csid0;
	uint32_t seen_rdi = 0, cmd;
	int ret = 0;
	uint8_t v;

	pc_csiphy_mark("ctest start: map sensor bus + CSID");
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!csid0 || !pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc ||
	    !pc_csiphy0_va) {
		printf("PANDORA SLICEB: ctest map failed\n");
		(void)pandora_log_sync();
		return;
	}
	for (unsigned i = 0; i < 2; i++) {
		printf("PANDORA SLICEB: ctest rcg%#x before cmd=%#x cfg=%#x\n", rcgs[i],
		    pc_rd(pc_camcc, rcgs[i]), pc_rd(pc_camcc, rcgs[i] + 4));
		pc_wr(pc_camcc, rcgs[i] + 4, 0x00100108u);
		cmd = pc_rd(pc_camcc, rcgs[i]);
		pc_wr(pc_camcc, rcgs[i], (cmd & ~0x80000000u) | 0x1u);
		for (unsigned k = 0; k < 50; k++) {
			if (!(pc_rd(pc_camcc, rcgs[i]) & 0x1u))
				break;
			pc_sleep(1);
		}
		printf("PANDORA SLICEB: ctest rcg%#x after cmd=%#x cfg=%#x\n", rcgs[i],
		    pc_rd(pc_camcc, rcgs[i]), pc_rd(pc_camcc, rcgs[i] + 4));
	}
	(void)pandora_log_sync();

	(void)pc_sensor_power_up();
	pc_sleep(20);
	(void)pc_sliceb_replay_cfg("wide-ctest");
	v = pc_sliceb_rd8(0x0100u, &ret);
	printf("PANDORA SLICEB: ctest before stream 0x0100=%#x\n", v);
	uint32_t base = pc_sliceb_arm(csid0, 0x00032103u);
	if (base) {
		pc_sliceb_stream_on(1);
		pc_sleep(30);
		{
			int rr = 0;
			printf("PANDORA SLICEB: p4test sensor 0100=%#x 0000=%#x "
			    "0300=%#x 0305=%#x 4600=%#x 4800=%#x\n",
			    pc_sliceb_rd8(0x0100u, &rr),
			    pc_sliceb_rd8(0x0000u, &rr),
			    pc_sliceb_rd8(0x0300u, &rr),
			    pc_sliceb_rd8(0x0305u, &rr),
			    pc_sliceb_rd8(0x4600u, &rr),
			    pc_sliceb_rd8(0x4800u, &rr));
			(void)pandora_log_sync();
		}
		seen_rdi = pc_sliceb_poll(csid0, 800, NULL, NULL);
	}
	printf("PANDORA SLICEB: ctest RESULT rdi=%#x sof=%u eof=%u arm=%#x\n",
	    seen_rdi, (seen_rdi & PC_RDIN_INPUT_SOF) ? 1u : 0u,
	    (seen_rdi & PC_RDIN_INPUT_EOF) ? 1u : 0u, base);
	(void)pandora_log_sync();
	pc_sliceb_stream_on(0);
	pc_csiphy_mark("ctest done (sensor left in standby)");
}

/* Read-only CSIPHY 2.4.0 observations, before stream-on and while streaming.
 * Vendor csiphy_v2_4_0 places interrupt status at 0x1138, not 0x102c:
 * 0x102c..0x1054 are interrupt configuration registers. Do not clear status
 * here or change IRQ masks; this probe polls CSID and owns no PHY IRQ handler.
 * Raw PHY bits are evidence for comparison, not proof of a valid CSI packet. */
static void
pc_sliceb_p4_phy_status(vm_offset_t phy4, const char *phase)
{
	uint32_t irq[PC_CSIPHY_V240_IRQ_COUNT];

	for (unsigned n = 0; n < PC_CSIPHY_V240_IRQ_COUNT; n++)
		irq[n] = pc_rd(phy4, PC_CSIPHY_V240_IRQ_STATUS(n));
	printf("PANDORA SLICEB: p4test v240 %s lane_en=%#x irq_mask0=%#x "
	    "refgen1184=%#x\n", phase,
	    pc_rd(phy4, PC_CSIPHY_V240_LANE_EN), pc_rd(phy4, 0x102cu),
	    pc_rd(phy4, 0x1184u));
	printf("PANDORA SLICEB: p4test v240 %s reset1000=%#x "
	    "common1084=%#x common108c=%#x\n", phase,
	    pc_rd(phy4, 0x1000u), pc_rd(phy4, 0x1084u), pc_rd(phy4, 0x108cu));
	printf("PANDORA SLICEB: p4test v240 %s irq 1138=%#x 113c=%#x "
	    "1140=%#x 1144=%#x 1148=%#x 114c=%#x 1150=%#x 1154=%#x "
	    "1158=%#x 115c=%#x 1160=%#x\n", phase,
	    irq[0], irq[1], irq[2], irq[3], irq[4], irq[5], irq[6], irq[7],
	    irq[8], irq[9], irq[10]);
	/* status_regs_2_4_0: DPHY status0=0xc0; lane stride=0x400;
	 * the primary DPHY clock lane has its own window at 0xe00. */
	printf("PANDORA SLICEB: p4test v240 %s dphy_status0 "
	    "00c0=%#x 04c0=%#x 08c0=%#x 0cc0=%#x 0ec0=%#x\n", phase,
	    pc_rd(phy4, 0x00c0u), pc_rd(phy4, 0x04c0u),
	    pc_rd(phy4, 0x08c0u), pc_rd(phy4, 0x0cc0u), pc_rd(phy4, 0x0ec0u));
	(void)pandora_log_sync();
}

/* csiphy4 probe (pandora_csiphy=14). Android vendor logs (user opened the main
 * camera) say:
 *   cam_sensor_power_up: Setup for Main Camera with csiphy index: 4
 *   cam_csiphy_core_cfg: CAM_ACQUIRE_DEV: 4 Type: DPHY
 *   CAM_ACQUIRE_DEV: 0 Type: CPHY   (csiphy0 is another camera)
 * So the wide sensor is on csiphy4 (0x952b000), not csiphy0 (0x9523000), which
 * explains why STATUS0..15 on csiphy0 is always 0. This brings up csiphy4 with
 * the same lane array, arms CSID with PHY_NUM_SEL=4 (RX_CFG0 0x432103), and
 * runs the verified slice-B1 sequence. It also dumps the CAMCC 0x20000 timer
 * RCG block so the right csi4phytimer source can be identified. */
static void
pc_sliceb_p4test(void)
{
	vm_offset_t phy4, csid0;
	uint32_t seen_rdi = 0;
	unsigned settle;

	pc_csiphy_mark("p4test start: csiphy4 + CAMCC timer block");
	phy4 = ml_io_map_unmappable(0x0952b000u, 0x2000u, VM_WIMG_IO);
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!phy4 || !csid0 || !pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc) {
		printf("PANDORA SLICEB: p4test map failed phy4=%#llx csid0=%#llx\n",
		    (unsigned long long)phy4, (unsigned long long)csid0);
		(void)pandora_log_sync();
		return;
	}
	for (unsigned off = 0x20000u; off <= 0x20078u; off += 0x10u) {
		printf("PANDORA SLICEB: p4test camcc[%#x] cmd=%#x cfg=%#x cbcr@+18=%#x\n",
		    off, pc_rd(pc_camcc, off), pc_rd(pc_camcc, off + 4),
		    pc_rd(pc_camcc, off + 0x18));
	}
	(void)pandora_log_sync();

	/* The clock driver loaded on this device is camcc_canoe (Canoe = SM8850),
	 * not the Kaanapali variant our local reference table came from. mainline
	 * camcc-sm8750 puts csiphy4_clk at 0x100a0, while that table says 0x200a0;
	 * we wrote 0x200a0 and it kept reading 0x8000001 (CLK_OFF=1) with bit0
	 * stuck at 0 - the signature of a register that is not the branch we
	 * think it is. The w72 probe proved both: camcc-canoe.ko extracted from
	 * vendor_boot has 0x200a0 twice (halt_reg + enable_reg) and 0x100a0 not
	 * at all, so 0x200xx is correct for Canoe. It also died on the very first
	 * read of 0x10000 - that bank is not clocked here, so touch 0x200xx only.
	 * Every CBCR reads 0x8000001: bit0 (enable) is already set, bit31
	 * (CLK_OFF) never clears. That is a missing parent clock, not a bad
	 * register, so dump PLL0 (MODE bit31 = lock) and the RCG M/N/D next. */
	/* w75 also showed the PHY itself is mute: hw_version STATUS12..15 all
	 * read 0 on both csiphy0 and csiphy4 even though TITAN_TOP GDSC is up
	 * (gdscr=0xfa22f800). Canoe has no cam_cc_csiphy_ahb clock - the PHY's
	 * register interface rides cam_cc_core_ahb_clk (0x21348), which still
	 * reads 0x8000000, i.e. enable bit clear. Turn it on and re-read the id
	 * so "no AHB clock" can be told apart from "PHY not powered". */
	{
		uint32_t coreahb = pc_rd(pc_camcc, PC_CORE_AHB_CBCR);
		pc_wr(pc_camcc, PC_CORE_AHB_CBCR, coreahb | PC_CBCR_ENABLE);
		(void)pc_wait_branch_on("core_ahb", PC_CORE_AHB_CBCR);
		printf("PANDORA SLICEB: core_ahb %#x -> %#x cam_top_ahb=%#x\n",
		    coreahb, pc_rd(pc_camcc, PC_CORE_AHB_CBCR),
		    pc_rd(pc_camcc, PC_CAM_TOP_AHB_CBCR));
		pc_wr(phy4, PC_CPHY_CTRL(6), 2u);
		pc_sleep(1);
		printf("PANDORA SLICEB: phy4 id=%#x %#x %#x %#x status0=%#x\n",
		    pc_rd(phy4, PC_CPHY_STATUS(12)), pc_rd(phy4, PC_CPHY_STATUS(13)),
		    pc_rd(phy4, PC_CPHY_STATUS(14)), pc_rd(phy4, PC_CPHY_STATUS(15)),
		    pc_rd(phy4, PC_CPHY_STATUS(0)));
		(void)pandora_log_sync();
	}
	printf("PANDORA SLICEB: p4test pll0 mode=%#x l=%#x alpha=%#x user=%#x "
	    "stat=%#x cfg=%#x\n", pc_rd(pc_camcc, 0x0u), pc_rd(pc_camcc, 0x4u),
	    pc_rd(pc_camcc, 0x8u), pc_rd(pc_camcc, 0x10u), pc_rd(pc_camcc, 0x14u),
	    pc_rd(pc_camcc, 0x18u));
	for (unsigned off = 0x20000u; off <= 0x200b0u; off += 4u) {
		uint32_t v = pc_rd(pc_camcc, off);
		if (v != 0u && v != 0xffffffffu)
			printf("PANDORA SLICEB: probe[%#x]=%#x\n", off, v);
	}
	(void)pandora_log_sync();

	/* cam_cc_pll0_config in camcc-canoe.ko says l=0x3e, alpha=0,
	 * config_ctl=0x8000, user_ctl_val=0x8408 and post_div_val=2, with
	 * post_div_table_pll0_out_odd = {val 2, div 3}. The live USER_CTL reads
	 * 0x44003e, whose post-div field [11:8] is 0 - PLL0 is locked but the
	 * ODD output (the csiNphytimer parent) runs a divider vendor never
	 * programmed. Write the vendor word with the ODD post-div and confirm
	 * MODE still shows lock. */
	pc_wr(pc_camcc, 0x10u, 0x8408u | (2u << 8));
	pc_sleep(1);
	printf("PANDORA SLICEB: pll0 user=%#x mode=%#x postdiv=%#x\n",
	    pc_rd(pc_camcc, 0x10u), pc_rd(pc_camcc, 0x0u),
	    (unsigned)((pc_rd(pc_camcc, 0x10u) >> 8) & 0xfu));
	(void)pandora_log_sync();

	struct pc_tpg_rcg p4t = { 0x20084u, 3u, 5u, "csi4phytimer" };
	struct pc_tpg_rcg p4c = { 0x21064u, 1u, 8u, "cphy_rx_266m" };
	(void)pc_tpg_rcg_set(&p4t);
	(void)pc_tpg_rcg_set(&p4c);
	pc_wr(pc_camcc, 0x2009cu, pc_rd(pc_camcc, 0x2009cu) | 0x1u);
	pc_wr(pc_camcc, 0x200a0u, pc_rd(pc_camcc, 0x200a0u) | 0x1u);
	(void)pc_wait_branch_on("csi4phytimer", 0x2009cu);
	(void)pc_wait_branch_on("csiphy4", 0x200a0u);
	printf("PANDORA SLICEB: p4test after pll0=%#x rcg=%#x/%#x b9c=%#x ba0=%#x "
	    "mnd=%#x/%#x/%#x\n", pc_rd(pc_camcc, 0x0u),
	    pc_rd(pc_camcc, 0x20084u), pc_rd(pc_camcc, 0x20088u),
	    pc_rd(pc_camcc, 0x2009cu), pc_rd(pc_camcc, 0x200a0u),
	    pc_rd(pc_camcc, 0x2008cu), pc_rd(pc_camcc, 0x20090u),
	    pc_rd(pc_camcc, 0x20094u));
	(void)pandora_log_sync();

	settle = pc_csiphy_settle(PC_WIDE_LINK_FREQ, PC_CPHY_TIMER_RATE);
	pc_csiphy_mark("p4test: csiphy4 reset + lanes_enable");
	/* Vendor v2.4.0 keeps reset asserted during configuration and releases
	 * a non-combo DPHY with 0x1000=2 after lane setup. Its table's third
	 * field (0x14/0x0a) is a delay in microseconds, not a register mask. */
	pc_wr(phy4, PC_CPHY_CTRL(0), 1u);
	delay(20);
	pc_wr(phy4, 0x1084u, 0u);
	pc_wr(phy4, 0x108cu, 0u);
	delay(1);
	pc_wr(phy4, PC_CSIPHY_V240_LANE_EN, PC_CSIPHY_V240_DPHY4_MASK);
	pc_wr(phy4, PC_CPHY_CTRL(6), 1u);
	pc_wr(phy4, PC_CPHY_CTRL(7), 0x7au);
	/* This mainline table already contains PHY-relative addresses for all
	 * four data lanes and the clock lane at 0xe00. Adding a lane stride to
	 * the entire table rebases later lanes into the 0x1000 common block
	 * (for example 0xc00 + 0x400 writes the PHY reset register). Apply it
	 * once, excluding common entries which this v2.4.0 probe sets itself. */
	for (unsigned i = 0; i < PC_CSIPHY_LANE_REGS_N; i++) {
		const struct pc_csiphy_lane_reg *r =
		    &pc_csiphy_lane_regs_x1e80100[i];
		if (r->type == 2 || r->addr >= 0x1000u)
			continue;
		uint32_t val = (r->type == 1) ? (settle & 0xffu) : r->val;
		pc_wr(phy4, r->addr, val);
		if (r->delay_us)
			delay(r->delay_us);
	}
	pc_wr(phy4, PC_CSIPHY_V240_LANE_EN, PC_CSIPHY_V240_DPHY4_MASK);
	pc_wr(phy4, PC_CPHY_CTRL(6), 1u);
	pc_wr(phy4, PC_CPHY_CTRL(7), 0x7Au);
	printf("PANDORA SLICEB: p4test after lanes CTRL5=%#x CTRL6=%#x CTRL7=%#x"
	    " ln0_14=%#x ln0_1c=%#x\n", pc_rd(phy4, PC_CPHY_CTRL(5)),
	    pc_rd(phy4, PC_CPHY_CTRL(6)), pc_rd(phy4, PC_CPHY_CTRL(7)),
	    pc_rd(phy4, 0x0014u), pc_rd(phy4, 0x001Cu));

	/* The vendor clock table's 0x28 row is typed SEC_CLK_LN_SETTINGS:
	 * cam_csiphy_program_dphy_clk_lane substitutes CLK_EN_SEL for the
	 * primary clock lane. Its literal reg_data=0 is not the written value. */
	pc_wr(phy4, 0x0E00u + 0x0028u, PC_CSIPHY_V240_CLK_EN_SEL);
	pc_wr(phy4, 0x0E00u + 0x0000u, 0x80u);
	pc_wr(phy4, 0x0E00u + 0x000Cu, 0xFFu);
	pc_wr(phy4, 0x0E00u + 0x0038u, 0x1Fu);
	printf("PANDORA SLICEB: p4test clk lane ctrl0=%#x ctrlC=%#x ctrl38=%#x ctrl28=%#x "
	    "ln3_ctrl0=%#x\n", pc_rd(phy4, 0x0E00u),
	    pc_rd(phy4, 0x0E00u + 0x0Cu), pc_rd(phy4, 0x0E00u + 0x38u),
	    pc_rd(phy4, 0x0E00u + 0x28u),
	    pc_rd(phy4, 0xC00u));
	(void)pandora_log_sync();
	for (unsigned n = 11; n <= 21; n++)
		pc_wr(phy4, PC_CPHY_CTRL(n), 0u);
	pc_wr(phy4, PC_CPHY_CTRL(0), 2u);
	delay(10);
	printf("PANDORA SLICEB: p4test phy4 CTRL5=%#x CTRL6=%#x CTRL7=%#x STATUS0=%#x\n",
	    pc_rd(phy4, PC_CPHY_CTRL(5)), pc_rd(phy4, PC_CPHY_CTRL(6)),
	    pc_rd(phy4, PC_CPHY_CTRL(7)), pc_rd(phy4, PC_CPHY_STATUS(0)));
	(void)pandora_log_sync();

	(void)pc_sensor_power_up();
	pc_sleep(20);
	(void)pc_sliceb_replay_cfg("wide-p4test");
	/* The =16 probe proved both writes are accepted (0x4600 0xf read back,
	 * 0x4800 0x64 -> 0x65) but it ran on csiphy0. The wide sensor sits on
	 * csiphy4, so repeat them here, on the real path, before arming CSID. */
	{
		int r8 = 0;
		uint8_t m = pc_sliceb_rd8(0x4800u, &r8);
		pc_sliceb_wprobe(0x4600u, 0x000fu, 1u, "p4test-lanes-4");
		pc_sliceb_wprobe(0x4800u, (uint16_t)(m | 0x01u), 1u, "p4test-mipi-en");
		printf("PANDORA SLICEB: p4test mipi 4600=%#x 4610=%#x 4800=%#x\n",
		    pc_sliceb_rd8(0x4600u, &r8), pc_sliceb_rd8(0x4610u, &r8),
		    pc_sliceb_rd8(0x4800u, &r8));
		(void)pandora_log_sync();
	}
	uint32_t base = pc_sliceb_arm(csid0, 0x00432103u);
	pc_sliceb_p4_phy_status(phy4, "before-stream");
	if (base) {
		pc_sliceb_stream_on(1);
		pc_sleep(30);
		{
			int rr = 0;
			printf("PANDORA SLICEB: p4test sensor 0100=%#x 0000=%#x "
			    "0300=%#x 0305=%#x 4600=%#x 4800=%#x\n",
			    pc_sliceb_rd8(0x0100u, &rr),
			    pc_sliceb_rd8(0x0000u, &rr),
			    pc_sliceb_rd8(0x0300u, &rr),
			    pc_sliceb_rd8(0x0305u, &rr),
			    pc_sliceb_rd8(0x4600u, &rr),
			    pc_sliceb_rd8(0x4800u, &rr));
			(void)pandora_log_sync();
		}
		seen_rdi = pc_sliceb_poll(csid0, 800, NULL, NULL);
	}
	pc_sliceb_p4_phy_status(phy4, "after-poll");
	printf("PANDORA SLICEB: p4test RESULT rdi=%#x sof=%u eof=%u arm=%#x "
	    "phy4_status0=%#x ctrl7=%#x\n", seen_rdi,
	    (seen_rdi & PC_RDIN_INPUT_SOF) ? 1u : 0u,
	    (seen_rdi & PC_RDIN_INPUT_EOF) ? 1u : 0u, base,
	    pc_rd(phy4, PC_CPHY_STATUS(0)), pc_rd(phy4, PC_CPHY_CTRL(7)));
	(void)pandora_log_sync();
	pc_sliceb_stream_on(0);
	pc_csiphy_mark("p4test done (sensor left in standby)");
}

/* PLL-enable probe (pandora_csiphy=15). The captured wide table starts with
 * 0x0103=1 (software reset) and then writes PLL dividers 0x0301=0, 0x0304=0x02,
 * 0x0305=0x23 - but NEVER 0x0300, and a live read of 0x0300 stays 0. On OV
 * sensors 0x0300 bit0 is the PLL1 enable; with the sensor reset and the PLL
 * left disabled there is no clock lane, which is exactly what both PHYs show
 * (STATUS0=0). This replays the table, writes 0x0300=1, then arms CSID and
 * streams. */
static void
pc_sliceb_ptest(void)
{
	vm_offset_t csid0;
	uint32_t seen_rdi = 0;
	uint8_t v;
	int ret = 0;

	pc_csiphy_mark("ptest start: replay + PLL1 enable 0x0300=1");
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!csid0 || !pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc ||
	    !pc_csiphy0_va) {
		printf("PANDORA SLICEB: ptest map failed\n");
		(void)pandora_log_sync();
		return;
	}
	(void)pc_sensor_power_up();
	pc_sleep(20);
	(void)pc_sliceb_replay_cfg("wide-ptest");
	v = pc_sliceb_rd8(0x0300u, &ret);
	printf("PANDORA SLICEB: ptest 0x0300 before=%#x\n", v);
	pc_sliceb_wprobe(0x0300u, 0x0001u, 1u, "pll1-enable");
	pc_sleep(30);
	v = pc_sliceb_rd8(0x0300u, &ret);
	printf("PANDORA SLICEB: ptest 0x0300 after=%#x\n", v);
	uint32_t base = pc_sliceb_arm(csid0, 0x00032103u);
	if (base) {
		pc_sliceb_stream_on(1);
		pc_sleep(30);
		{
			int rr = 0;
			printf("PANDORA SLICEB: p4test sensor 0100=%#x 0000=%#x "
			    "0300=%#x 0305=%#x 4600=%#x 4800=%#x\n",
			    pc_sliceb_rd8(0x0100u, &rr),
			    pc_sliceb_rd8(0x0000u, &rr),
			    pc_sliceb_rd8(0x0300u, &rr),
			    pc_sliceb_rd8(0x0305u, &rr),
			    pc_sliceb_rd8(0x4600u, &rr),
			    pc_sliceb_rd8(0x4800u, &rr));
			(void)pandora_log_sync();
		}
		seen_rdi = pc_sliceb_poll(csid0, 800, NULL, NULL);
	}
	printf("PANDORA SLICEB: ptest RESULT rdi=%#x sof=%u eof=%u arm=%#x\n",
	    seen_rdi, (seen_rdi & PC_RDIN_INPUT_SOF) ? 1u : 0u,
	    (seen_rdi & PC_RDIN_INPUT_EOF) ? 1u : 0u, base);
	(void)pandora_log_sync();
	pc_sliceb_stream_on(0);
	pc_csiphy_mark("ptest done (sensor left in standby)");
}

/* MIPI-enable probe (pandora_csiphy=16). Neither PHY sees a lane, and the
 * captured table writes PLL dividers but no MIPI-output control. On OV sensors
 * 0x4800 bit0 is the MIPI enable and 0x4600/0x4610 select lanes; if the table
 * never sets them, the sensor can be "streaming" yet drive no clock lane.
 * This reads the PLL/lane/MIPI group after the replay, sets only bit0 of
 * 0x4800 (preserving every other bit), then arms CSID and streams. */
static void
pc_sliceb_mitest(void)
{
	static const uint16_t regs[] = { 0x0300u, 0x0301u, 0x0302u, 0x0303u,
	    0x0304u, 0x0305u, 0x0306u, 0x0307u, 0x4600u, 0x4610u, 0x4800u, 0x4810u };
	vm_offset_t csid0;
	uint32_t seen_rdi = 0;
	uint8_t r[12], v;
	int ret = 0;

	pc_csiphy_mark("mitest start: PLL/MIPI/lane group + MIPI enable");
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!csid0 || !pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc ||
	    !pc_csiphy0_va) {
		printf("PANDORA SLICEB: mitest map failed\n");
		(void)pandora_log_sync();
		return;
	}
	(void)pc_sensor_power_up();
	pc_sleep(20);
	(void)pc_sliceb_replay_cfg("wide-mitest");
	for (unsigned i = 0; i < 12; i++)
		r[i] = pc_sliceb_rd8(regs[i], &ret);
	printf("PANDORA SLICEB: mitest pll 0300..0307 = %#x %#x %#x %#x %#x %#x %#x %#x\n",
	    r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
	printf("PANDORA SLICEB: mitest mipi 4600=%#x 4610=%#x 4800=%#x 4810=%#x\n",
	    r[8], r[9], r[10], r[11]);
	(void)pandora_log_sync();

	v = pc_sliceb_rd8(0x4800u, &ret);
	pc_sliceb_wprobe(0x4800u, (uint16_t)(v | 0x01u), 1u, "mipi-enable-bit0");
	/* The vendor sensormodule bin pairs 0x4600=0x0f with 0x4800=0x0f for the
	 * 4-lane mode, and the replayed table never touches 0x4600 at all: after
	 * replay the sensor still reads 0x4600=0x1 (one lane) while csiphy4 is
	 * armed for four lanes. Set the lane mask explicitly and report it. */
	pc_sliceb_wprobe(0x4600u, 0x000fu, 1u, "mipi-lanes-4");
	pc_sleep(20);
	printf("PANDORA SLICEB: mitest lanes 4600=%#x 4610=%#x\n",
	    pc_sliceb_rd8(0x4600u, &ret), pc_sliceb_rd8(0x4610u, &ret));
	(void)pandora_log_sync();
	pc_sleep(30);
	printf("PANDORA SLICEB: mitest 0x4800 before=%#x after=%#x\n", v,
	    pc_sliceb_rd8(0x4800u, &ret));
	(void)pandora_log_sync();

	uint32_t base = pc_sliceb_arm(csid0, 0x00032103u);
	if (base) {
		pc_sliceb_stream_on(1);
		pc_sleep(30);
		{
			int rr = 0;
			printf("PANDORA SLICEB: p4test sensor 0100=%#x 0000=%#x "
			    "0300=%#x 0305=%#x 4600=%#x 4800=%#x\n",
			    pc_sliceb_rd8(0x0100u, &rr),
			    pc_sliceb_rd8(0x0000u, &rr),
			    pc_sliceb_rd8(0x0300u, &rr),
			    pc_sliceb_rd8(0x0305u, &rr),
			    pc_sliceb_rd8(0x4600u, &rr),
			    pc_sliceb_rd8(0x4800u, &rr));
			(void)pandora_log_sync();
		}
		seen_rdi = pc_sliceb_poll(csid0, 800, NULL, NULL);
	}
	printf("PANDORA SLICEB: mitest RESULT rdi=%#x sof=%u eof=%u arm=%#x\n",
	    seen_rdi, (seen_rdi & PC_RDIN_INPUT_SOF) ? 1u : 0u,
	    (seen_rdi & PC_RDIN_INPUT_EOF) ? 1u : 0u, base);
	(void)pandora_log_sync();
	pc_sliceb_stream_on(0);
	pc_csiphy_mark("mitest done (sensor left in standby)");
}

/* Combined-fix probe (pandora_csiphy=17). Each individual fact below was
 * verified separately but never together:
 *   - the FULL table must be replayed: the writes that set PLL 0x0301/0x0304/
 *     0x0305 live AFTER the first stream-on (truncated replay leaves them at
 *     0x40/0x05/0xdc, full replay gives 0x00/0x02/0x23);
 *   - cphy_rx and csid must be 266.67 MHz (Android clk_summary), not 400;
 *   - CSID mux must be the real csiphy0 value 0x00032103.
 * Sequence: retime -> full table -> standby -> read PLL -> arm CSID -> stream. */
static void
pc_sliceb_xtest(void)
{
	static const uint32_t rcgs[] = { 0x21064u, 0x212a4u };
	vm_offset_t csid0;
	uint32_t seen_rdi = 0, cmd;
	int ret = 0;
	uint8_t v;

	pc_csiphy_mark("xtest start: full table + 266.67MHz + real mux");
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!csid0 || !pc_bdistm || !pc_tlmm || !pc_cci[0] || !pc_camcc ||
	    !pc_csiphy0_va) {
		printf("PANDORA SLICEB: xtest map failed\n");
		(void)pandora_log_sync();
		return;
	}
	for (unsigned i = 0; i < 2; i++) {
		pc_wr(pc_camcc, rcgs[i] + 4, 0x00100108u);
		cmd = pc_rd(pc_camcc, rcgs[i]);
		pc_wr(pc_camcc, rcgs[i], (cmd & ~0x80000000u) | 0x1u);
		for (unsigned k = 0; k < 50; k++) {
			if (!(pc_rd(pc_camcc, rcgs[i]) & 0x1u))
				break;
			pc_sleep(1);
		}
		printf("PANDORA SLICEB: xtest rcg%#x cmd=%#x cfg=%#x\n", rcgs[i],
		    pc_rd(pc_camcc, rcgs[i]), pc_rd(pc_camcc, rcgs[i] + 4));
	}
	(void)pc_sensor_power_up();
	pc_sleep(20);
	printf("PANDORA SLICEB: xtest full replay begin\n");
	(void)pandora_log_sync();
	pc_sensor_apply_tbl(pc_wide_tbl, pc_wide_tbl_n, PC_SLICEB_MASTER,
	    PC_SLICEB_SLAVE, 1u, 0u, "wide-xtest");
	pc_sliceb_stream_on(0);
	pc_sleep(2);
	printf("PANDORA SLICEB: xtest pll 0301=%#x 0304=%#x 0305=%#x 0100=%#x\n",
	    pc_sliceb_rd8(0x0301u, &ret), pc_sliceb_rd8(0x0304u, &ret),
	    pc_sliceb_rd8(0x0305u, &ret), pc_sliceb_rd8(0x0100u, &ret));
	(void)pandora_log_sync();

	uint32_t base = pc_sliceb_arm(csid0, 0x00032103u);
	if (base) {
		pc_sliceb_stream_on(1);
		pc_sleep(30);
		v = pc_sliceb_rd8(0x0100u, &ret);
		seen_rdi = pc_sliceb_poll(csid0, 800, NULL, NULL);
		printf("PANDORA SLICEB: xtest 0100 after stream=%#x\n", v);
	}
	printf("PANDORA SLICEB: xtest RESULT rdi=%#x sof=%u eof=%u arm=%#x\n",
	    seen_rdi, (seen_rdi & PC_RDIN_INPUT_SOF) ? 1u : 0u,
	    (seen_rdi & PC_RDIN_INPUT_EOF) ? 1u : 0u, base);
	(void)pandora_log_sync();
	pc_sliceb_stream_on(0);
	pc_csiphy_mark("xtest done (sensor left in standby)");
}

/* Vendor CSIPHY 2.4.0 3-phase tables, generated from
 * cam_csiphy_2_4_0_hwreg.h: csiphy_3ph_v2_4_0_reg and
 * datarate_240_2p6Gsps (the 2.667 Gsps trio rate of an 8 Gbps CPHY link).
 * Generated table bytes are kept verbatim; type 1/2 substitute the computed
 * settle count, type 3 is the CDR lane value written with sweep disabled. */
struct pc_csiphy_3ph_reg { uint32_t addr; uint32_t val; unsigned delay_us; unsigned type; };
static const struct pc_csiphy_3ph_reg pc_csiphy_3ph_base_regs[] = {
	{ 0x0094, 0x0d, 0, 0 },	/* v71 wrote 0x01; Android 0x294/0x694/0xA94 read 0x0d */
	{ 0x00f4, 0x00, 0, 0 },
	{ 0x00f8, 0x00, 0, 0 },
	{ 0x00fc, 0x00, 0, 0 },
	{ 0x00f0, 0xef, 211, 0 },
	{ 0x0004, 0x00, 0, 0 },
	{ 0x00e4, 0x00, 0, 0 },
	{ 0x00e8, 0x7f, 0, 0 },
	{ 0x00ec, 0x7f, 0, 0 },
	{ 0x0018, 0x3e, 0, 0 },
	{ 0x001c, 0x41, 0, 0 },
	{ 0x0020, 0x41, 0, 0 },
	{ 0x020C, 0x23, 0, 0 },	/* v84: Android lane settle_cnt=0x23 (35) */
	{ 0x0024, 0x7f, 0, 0 },
	{ 0x0028, 0x00, 0, 0 },
	{ 0x002c, 0x00, 0, 0 },
	{ 0x0064, 0x01, 0, 0 },
	{ 0x0044, 0xb2, 0, 0 },
	{ 0x0110, 0x35, 0, 0 },
	{ 0x00bc, 0xd0, 0, 0 },
	{ 0x0054, 0x00, 0, 0 },
	{ 0x0040, 0x00, 0, 0 },
	{ 0x0060, 0xa8, 0, 0 },
	{ 0x0084, 0x00, 0, 0 },
	{ 0x0090, 0x02, 0, 0 },
};
#define PC_CSIPHY_3PH_BASE_REGS_N 25
/* v27: Android's actual 8 Gbps selection is the 3.5 Gsps band, not the
 * 2.6 Gsps table used through v26. The vendor selector walks ascending
 * bandwidth limits (3.3G = 7.524 Gbps, 3.5G = 7.98 Gbps), so 8 Gbps falls
 * into 3.5G. Values below are from two independent, complete CSIPHY0 dumps
 * of this device's qcom,csiphy-v2.4.0-1 variant. Only four AFE fields differ
 * from 2.6G (0x6c/0x74/0x78/0x8c); settle remains the observed 35. */
/* v57: exact vendor datarate_240_4p0Gsps_1, the high-rate table owned by the
 * qcom,csiphy-v2.4.0-1 register set. This PHY is the -1 variant (DT says so,
 * and the vendor module carries ctrl_reg_2_4_0_1 / data_rate_settings_2_4_0_1),
 * but every probe through v56 used the plain 2_4_0 tables. The -1 high-rate
 * row is 0x68=f1 0x6c=07 0x70=00 0x74=03 0x8c=38, i.e. the same analog front
 * end as 3p5Gsps_2 but CDR 0x78=0x0c. 0x0c/0x08 are the settle low/high
 * bytes; the observed Android settle count 35 is substituted into 0x0c. */
static const struct pc_csiphy_3ph_reg pc_csiphy_3ph_3p5g_regs[] = {
	{ 0x0068, 0xf1, 0, 0 },
	{ 0x006c, 0x3d, 0, 0 },
	{ 0x0070, 0x00, 0, 0 },
	{ 0x0074, 0x03, 0, 0 },
	{ 0x0078, 0x0f, 0, 0 },
	{ 0x0088, 0x00, 0, 0 },
	{ 0x008c, 0x30, 0, 0 },
	{ 0x0090, 0x02, 0, 0 },
	{ 0x000c, 0x1e, 0, 1 },
	{ 0x0008, 0x00, 0, 2 },
	{ 0x0010, 0x00, 0, 0 },
	{ 0x0014, 0x00, 0, 0 },
};
#define PC_CSIPHY_3PH_3P5G_REGS_N 12

/* v73: Android reports Datarate 8000000000 (8 Gbps -> 2.667 Gsps trio rate),
 * not 3.5 Gsps. 2p6 table with the corrected 266.7 MHz cphy_rx clock; every
 * previous 2.6G probe was at 400 MHz and never locked. */
static const struct pc_csiphy_3ph_reg pc_csiphy_3ph_2p6g_regs[] = {
	{ 0x0068, 0xf1, 0, 0 },
	{ 0x006c, 0x1d, 0, 0 },
	{ 0x0070, 0x00, 0, 0 },
	{ 0x0074, 0x00, 0, 0 },
	{ 0x0078, 0x1c, 0, 3 },
	{ 0x0088, 0x00, 0, 0 },
	{ 0x008c, 0x03, 0, 0 },
	{ 0x0090, 0x02, 0, 0 },
	{ 0x000c, 0x22, 0, 1 },
	{ 0x0008, 0x00, 0, 2 },
	{ 0x0010, 0x00, 0, 0 },
	{ 0x0014, 0x00, 0, 0 },
};
#define PC_CSIPHY_3PH_2P6G_REGS_N 12
/* v79: exact Android live AFE, decoded from cam_csiphy_io_dump (2048 regs)
 * while Camera ID 5 streamed 4096x2304: lane0 0x268=f1, 0x26c=07, 0x274=03,
 * 0x278=0c, 0x28c=38, 0x294=0d, 0x20c=23(settle35), 0x310=35. This is
 * datarate_240_4p0Gsps_1, not 2p6/3p5_2: CDR 0x78=0x0c and 0x6c=0x07. */
static const struct pc_csiphy_3ph_reg pc_csiphy_3ph_4p0g_regs[] = {
	{ 0x0068, 0xf1, 0, 0 },
	{ 0x006c, 0x07, 0, 0 },
	{ 0x0070, 0x00, 0, 0 },
	{ 0x0074, 0x03, 0, 0 },
	{ 0x0078, 0x0c, 0, 3 },
	{ 0x0088, 0x00, 0, 0 },
	{ 0x008c, 0x38, 0, 0 },
	{ 0x0090, 0x02, 0, 0 },
	{ 0x000c, 0x1c, 0, 1 },
	{ 0x0008, 0x00, 0, 2 },
	{ 0x0010, 0x00, 0, 0 },
	{ 0x0014, 0x00, 0, 0 },
};
#define PC_CSIPHY_3PH_4P0G_REGS_N 12

/* CPHY probe (pandora_csiphy=18). The live Android camera HAL binds the wide
 * sensor to CSIPHY0 as a THREE-LANE CPHY device, not to csiphy4/DPHY:
 *   CAM_START_PHYDEV: 0, CSID:2, Type: CPHY, slot: 0, skew_en: 0,
 *   Datarate: 8000000000, Settlecount: 35
 *   lane_reg_addr 0x1014 lane_assign 0x210 lane_enable 0x2a
 * and the CAMCC golden dump taken while that camera streamed shows
 *   cam_cc_cphy_rx_clk_src CFG_RCGR=0x00100108 (266.67 MHz), CMD_RCGR=0x2
 *   cam_cc_csiphy0_clk     CBCR=0x08000001 (running)
 *   cam_cc_csid_clk_src    CFG_RCGR=0x00100105, cam_cc_csid_clk CBCR=0x1
 *   cam_cc_csi4phytimer_*  root off (a D-PHY timer is not used by CPHY)
 * w79..w83 configured csiphy4 as 4-lane D-PHY, which this sensor never uses.
 * This probe applies the vendor 2.4.0 3-phase lane/datarate tables at the
 * vendor CPHY lane offsets 0x0200/0x0600/0x0A00, enables the same clock state
 * Android uses while streaming, and arms CSID2 with
 * (phy 0 << 20) | (lane_assign 0x210 << 4) | (lane_cnt-1 = 2). */
static void
pc_sliceb_cphy_phy_status(vm_offset_t phy0, const char *phase)
{
	uint32_t t0 = pc_rd(phy0, 0x0358u), t1 = pc_rd(phy0, 0x0758u),
	    t2 = pc_rd(phy0, 0x0B58u);

	/* Vendor cam_csiphy_core.c reads each trio status masked with 0x1F and
	 * treats 0 or 8 as the normal idle/locked value; anything else is worth
	 * reporting. Raw values are printed so the mask is auditable. */
	printf("PANDORA SLICEB: cphytest %s stat1138=%#x trio=%#x/%#x/%#x "
	    "trio_low=%#x/%#x/%#x refgen=%#x irq=%#x/%#x\n", phase,
	    pc_rd(phy0, 0x1138u), t0, t1, t2, t0 & 0x1Fu, t1 & 0x1Fu, t2 & 0x1Fu,
	    pc_rd(phy0, 0x1184u), pc_rd(phy0, 0x1138u), pc_rd(phy0, 0x113cu));
	/* v70: vendor cam_csiphy_common_status_reg_dump addresses this block at
	 * PHY+0x1138, 20 words (0x1138..0x1184). Earlier probes read 0x0340 and
	 * 0x0358/0x758/0xB58, which are not the common status block; Android's
	 * live reference is STATUS0=0 STATUS1=4 STATUS3=0x80 STATUS6=0x10
	 * STATUS11=0x2a STATUS19=0xd6. Print the whole block in one line so the
	 * comparison is exact. */
	{
		uint32_t cs[20];

		for (unsigned i = 0; i < 20; i++)
			cs[i] = pc_rd(phy0, 0x1138u + i * 4u);
		printf("PANDORA SLICEB: cphytest %s common1138="
		    "%#x/%#x/%#x/%#x/%#x/%#x/%#x/%#x/%#x/%#x/"
		    "%#x/%#x/%#x/%#x/%#x/%#x/%#x/%#x/%#x/%#x\n", phase,
		    cs[0], cs[1], cs[2], cs[3], cs[4], cs[5], cs[6], cs[7],
		    cs[8], cs[9], cs[10], cs[11], cs[12], cs[13], cs[14],
		    cs[15], cs[16], cs[17], cs[18], cs[19]);
	}
	{
		static const uint32_t lanes[3] = { 0x0200u, 0x0600u, 0x0A00u };
		unsigned dead = 0;

		for (unsigned i = 0; i < 3; i++) {
			uint32_t a = pc_rd(phy0, lanes[i] + 0x178u);
			uint32_t b = pc_rd(phy0, lanes[i] + 0x17cu);
			uint32_t c = pc_rd(phy0, lanes[i] + 0x180u);

			printf("PANDORA SLICEB: cphytest %s lane%u st14_16="
			    "%#x/%#x/%#x\n", phase, i, a, b, c);
			if (!a && !b && !c)
				dead++;
		}
		/* v95: the 11-20 17:36 boot was the only full-replay boot whose
		 * lane bank read back as nine zeros (ctrl0=0xe, refgen=0xd5 and
		 * common1138 were normal) and which then showed rx=0x70000 with
		 * rdin=0. Make that condition loud so the next boot can confirm
		 * or refute it instead of inferring it from a log diff. */
		/* v95: vendor `csiphy_3ph_v2_4_0_reg` starts with {lane+0x94 = 0x0d}
		 * (the C-PHY lane mode word) and `csiphy_reset_exit_reg_2_4_0` says
		 * {0x1000 = 0x02, delay 10}, while this driver writes 0x1000=0x0E and
		 * never writes 0x94. Read both back so one boot can tell whether the
		 * lane bank is dead because the lane mode word / reset state diverges
		 * from vendor (cf. the 11-20 17:36 boot: nine lane reads all zero). */
		printf("PANDORA SLICEB: v95 phy-state %s reset1000=%#x "
		    "lane94=%#x/%#x/%#x\n", phase, pc_rd(phy0, 0x1000u),
		    pc_rd(phy0, lanes[0] + 0x94u), pc_rd(phy0, lanes[1] + 0x94u),
		    pc_rd(phy0, lanes[2] + 0x94u));
		if (dead)
			printf("PANDORA SLICEB: v95 lane-bank %s dead=%u/3\n",
			    phase, dead);
	}
	(void)pandora_log_sync();
}

/* Infra bring-up shared with the TPG path. The TPG probe enables the titan-top
 * GDSC, the six camera RCGs, CORE_AHB and the thirteen AHB/camnoc/vfe branches,
 * and with that tree CSID0 acks reset (log-cam-p6diag-w41: rst_done=1
 * top_irq=0x1). The w84 probe only ran csiphy0/csid_rx/csid, so CSID2's reset
 * FSM sat behind unclocked CPAS/camnoc AHB and never raised INFO_RST_DONE.
 * Reuse the proven tree instead of inventing a new one. */
static void
pc_sliceb_infra_up(const char *tag)
{
	static const uint32_t gdscs[4] = {
		PC_GDSCR, PC_TFE0_GDSCR, PC_TFE1_GDSCR, PC_TFE2_GDSCR };
	static const char *gdsc_names[4] = { "titan_top", "tfe_0", "tfe_1", "tfe_2" };
	/* v12: complete the per-IFE trees. CSID0/1/2 share every csid clock (DT:
	 * the three csid1080 nodes list the same csid_clk_src/csid/csiphy_rx
	 * phandles; camcc-kaanapali.c has ONE csid RCG 0x212a4 and one csid
	 * branch 0x212bc), yet the v11 discriminator showed CSID0 acking the
	 * strobe while CSID1 and CSID2 never do. The per-instance resources left
	 * are the paired TFE/IFE blocks: camcc-kaanapali.c gives each tfe_N its
	 * own RCG parent PLL (tfe_0 0x21018<-PLL3 0x3000, tfe_1 0x21094<-PLL4
	 * 0x4000, tfe_2 0x210f8<-PLL5 0x5000; identical TAYCAN_EKO_T program as
	 * the proven PLL3 call), main (0x21030/0x210ac/0x21110) and
	 * main_fast_ahb (0x2105c/0x210d8/0x2113c) branches. The TPG set only
	 * completed ife0's tree (it never used ife1/2), and the v11 trial even
	 * ran with the tfe_0 RCG update=TIMEOUT (PLL3 off) while CSID0 still
	 * acked - so the lever completes all three trees instead of guessing
	 * which instance needs them. camcc also lists cam_cc_camnoc_xo_clk
	 * (0x2130c, XO parent) as the one camnoc clock the TPG set omits
	 * (CAMERA_W84 22.7 lever 2, whose precondition "infra up, reset still
	 * failing" is now met). */
	static const struct pc_tpg_rcg v12_rcgs[] = {
		{ 0x21094u, 6u, 1u, "tfe_1" },  /* PLL4_EVEN/1 = 360.28 MHz */
		{ 0x210f8u, 6u, 1u, "tfe_2" }   /* PLL5_EVEN/1 = 360.28 MHz */
	};
	static const uint32_t v12_branches[] = {
		0x210acu, 0x21110u,             /* tfe_1/2_main */
		0x210d8u, 0x2113cu,             /* tfe_1/2_main_fast_ahb */
		0x21124u, 0x21140u,             /* tfe_2_bayer / bayer_fast_ahb */
		0x2130cu                        /* camnoc_xo */
	};

	for (unsigned i = 0; i < 4; i++)
		(void)pc_tpg_gdsc_up(gdscs[i], gdsc_names[i]);
	(void)pc_tpg_pll_enable(0x3000u, 0x00480025u, 0x8777u, 0x40fu, "pll3");
	(void)pc_tpg_pll_enable(0x4000u, 0x00480025u, 0x8777u, 0x40fu, "pll4");
	(void)pc_tpg_pll_enable(0x5000u, 0x00480025u, 0x8777u, 0x40fu, "pll5");
	for (unsigned i = 0; i < PC_TPG_NRCG; i++)
		(void)pc_tpg_rcg_set(&pc_tpg_rcgs[i]);
	for (unsigned i = 0; i < sizeof(v12_rcgs) / sizeof(v12_rcgs[0]); i++)
		(void)pc_tpg_rcg_set(&v12_rcgs[i]);
	pc_wr(pc_camcc, PC_CORE_AHB_CBCR,
	    pc_rd(pc_camcc, PC_CORE_AHB_CBCR) | PC_CBCR_ENABLE);
	pc_sleep(1);
	for (unsigned i = 0; i < PC_TPG_NBRANCH; i++)
		pc_wr(pc_camcc, pc_tpg_branches[i],
		    pc_rd(pc_camcc, pc_tpg_branches[i]) | PC_CBCR_ENABLE);
	pc_sleep(2);
	for (unsigned i = 0; i < sizeof(v12_branches) / sizeof(v12_branches[0]); i++) {
		pc_wr(pc_camcc, v12_branches[i],
		    pc_rd(pc_camcc, v12_branches[i]) | PC_CBCR_ENABLE);
		(void)pc_wait_branch_on(tag, v12_branches[i]);
	}
	printf("PANDORA SLICEB: %s infra core_ahb=%#x cpas_ahb=%#x fast_ahb=%#x "
	    "rt=%#x nrt=%#x qdss=%#x tfe0main=%#x tfe1main=%#x tfe2main=%#x "
	    "tfe2bayer=%#x tfe2bayer_fast=%#x camnoc_xo=%#x\n", tag,
	    pc_rd(pc_camcc, PC_CORE_AHB_CBCR), pc_rd(pc_camcc, 0x2137cu),
	    pc_rd(pc_camcc, 0x2136cu), pc_rd(pc_camcc, 0x212e4u),
	    pc_rd(pc_camcc, 0x212f8u), pc_rd(pc_camcc, 0x21330u),
	    pc_rd(pc_camcc, 0x21030u), pc_rd(pc_camcc, 0x210acu),
	    pc_rd(pc_camcc, 0x21110u), pc_rd(pc_camcc, 0x21124u),
	    pc_rd(pc_camcc, 0x21140u), pc_rd(pc_camcc, 0x2130cu));
	(void)pandora_log_sync();
}

/* v37: Android sets CAM_START_PHYDEV ~54 ms before the sensor starts
 * streaming; our probe arms CSIPHY0 ~6 s before the replay tail writes
 * 0x0100=1. Re-run the exact vendor 2.4.0 3-phase programming block AFTER
 * the replay, while the sensor is already streaming, to test whether the
 * PHY's lane/CDR state decays or latches off during that idle gap. The
 * sequence and values are identical to the one at cphytest start; only the
 * timing relative to sensor stream-on changes. */
static void
pc_csiphy0_rearm(vm_offset_t phy0, unsigned settle)
{
	static const uint32_t lanes[3] = { 0x0200u, 0x0600u, 0x0A00u };
	static const struct { uint32_t addr; uint32_t val; } irq[11] = {
		{ 0x102Cu, 0xffu }, { 0x1030u, 0xffu }, { 0x1034u, 0xfbu },
		{ 0x1038u, 0xffu }, { 0x103Cu, 0x7fu }, { 0x1040u, 0xffu },
		{ 0x1044u, 0xffu }, { 0x1048u, 0xefu }, { 0x104Cu, 0xffu },
		{ 0x1050u, 0xffu }, { 0x1054u, 0xffu },
	};

	pc_wr(phy0, 0x1000u, 0x01u);
	delay(20);
	{
		uint32_t refgen = 0;
		unsigned waited = 0;

		for (; waited < 100u; waited++) {
			refgen = pc_rd(phy0, 0x1184u);
			if (refgen & 0x80u)
				break;
			pc_sleep(1);
		}
		printf("PANDORA SLICEB: v37 rearm refgen=%#x ready=%u wait_ms=%u\n",
		    refgen, (refgen & 0x80u) ? 1u : 0u, waited);
		(void)pandora_log_sync();
	}
	pc_wr(phy0, 0x1084u, 0x00u);
	pc_wr(phy0, 0x108Cu, 0x0Eu);
	pc_wr(phy0, 0x101Cu, 0x7Au);
	pc_wr(phy0, 0x1018u, 0x01u);
	/* v51: vendor update_lane_selection writes lane_enable_mask | readl(0x1014).
	 * Android's live value is 0x2a. v49's 0x23a was wrong: 0x1014 does not carry
	 * lane_assign (that is CSID RX_CFG0's 0x210), and bit9 filtered. */
	pc_wr(phy0, PC_CSIPHY_V240_LANE_EN, 0x2Au);	/* v61: 0x2A lost lock */
	for (unsigned l = 0; l < 3; l++) {
		uint32_t off = lanes[l];

		for (unsigned i = 0; i < PC_CSIPHY_3PH_BASE_REGS_N; i++) {
			const struct pc_csiphy_3ph_reg *r = &pc_csiphy_3ph_base_regs[i];

			pc_wr(phy0, off + r->addr, r->val);
			if (r->delay_us)
				delay(r->delay_us);
		}
		for (unsigned i = 0; i < PC_CSIPHY_3PH_4P0G_REGS_N; i++) {
			const struct pc_csiphy_3ph_reg *r = &pc_csiphy_3ph_4p0g_regs[i];
			uint32_t val = r->val;

			if (r->type == 1u)
				val = settle & 0xffu;
			else if (r->type == 2u)
				val = (settle >> 8) & 0xffu;
			pc_wr(phy0, off + r->addr, val);
			if (r->delay_us)
				delay(r->delay_us);
		}
	}
	pc_wr(phy0, PC_CSIPHY_V240_LANE_EN, 0x2Au);	/* v61: 0x2A lost lock */
	for (unsigned pass = 0; pass < 2; pass++) {
		for (unsigned k = 0; k < 11; k++) {
			pc_wr(phy0, irq[k].addr, irq[k].val);
			if (k == 10)
				delay(100);
		}
	}
	pc_wr(phy0, 0x1000u, 0x0Eu);
	delay(10);
	printf("PANDORA SLICEB: v37 rearm done ctrl0=%#x lane_en=%#x "
	    "refgen=%#x\n", pc_rd(phy0, 0x1000u),
	    pc_rd(phy0, PC_CSIPHY_V240_LANE_EN), pc_rd(phy0, 0x1184u));
	(void)pandora_log_sync();
}

/* v45: the WM block is 0x1500 + 0x100*index on tfe1080, but the vendor
 * rdi_hw_info table maps RDI0 to WM bit 12/13 (blocks 0x2100/0x2200), not
 * mainline's 0x17 (0x2c00). Parameterize the block so one boot can sweep the
 * three candidates and use frame bytes, not CSID BUF_DONE, as the oracle. */
static void
pc_sliceb_vfe2_arm_at(vm_offset_t vfe2, uint32_t wm)
{
	uint32_t stride = 4096u * 10u / 8u;               /* 5120 */
	uint32_t incr = (stride * 2304u) >> 8;            /* 46080 */

	pc_wr(vfe2, 0x1008u, 0x7ffffffu);  /* WM_CGC_OVERRIDE */
	pc_wr(vfe2, 0x1128u, 0x0u);        /* WM_TEST_BUS_CTRL */
	pc_wr(vfe2, wm + 0x08u, incr);     /* WM_FRAME_INCR */
	pc_wr(vfe2, wm + 0x0cu, 0xffffu);  /* WM_IMAGE_CFG_0 */
	pc_wr(vfe2, wm + 0x14u, 0xffffu);  /* WM_IMAGE_CFG_2 */
	pc_wr(vfe2, wm + 0x18u, 0x0u);     /* WM_PACKER_CFG */
	pc_wr(vfe2, wm + 0x30u, 0x0u);     /* IRQ_SUBSAMPLE_PERIOD */
	pc_wr(vfe2, wm + 0x34u, 0x1u);     /* IRQ_SUBSAMPLE_PATTERN */
	pc_wr(vfe2, wm + 0x38u, 0x0u);     /* FRAMEDROP_PERIOD */
	pc_wr(vfe2, wm + 0x3cu, 0x1u);     /* FRAMEDROP_PATTERN */
	pc_wr(vfe2, wm + 0x60u, 0x1u);     /* MMU_PREFETCH_CFG */
	pc_wr(vfe2, wm + 0x64u, 0xffffffffu); /* MMU_PREFETCH_MAX_OFFSET */
	pc_wr(vfe2, wm + 0x04u, (uint32_t)(PC_CAM_IOVA >> 8)); /* IMAGE_ADDR */
	pc_wr(vfe2, wm + 0x00u, 0x10001u); /* WM_CFG: EN | MODE */
	printf("PANDORA SLICEB: v45 VFE2 WM off=%#x cfg=%#x addr=%#x incr=%#x\n",
	    wm, pc_rd(vfe2, wm), pc_rd(vfe2, wm + 0x04u),
	    pc_rd(vfe2, wm + 0x08u));
	(void)pandora_log_sync();
}

static void
pc_sliceb_vfe2_arm(vm_offset_t vfe2)
{
	pc_sliceb_vfe2_arm_at(vfe2, 0x2c00u);
}

static void
pc_sliceb_cphytest(void)
{
	static const uint32_t lane_off[] = { 0x0200u, 0x0600u, 0x0A00u };	/* v75: vendor/Android natural order */
	static const uint32_t rcgs[2][2] = {
		{ 0x21064u, 0x00100108u },	/* cphy_rx_clk_src 266.67 MHz */
		{ 0x212a4u, 0x00100105u },	/* csid_clk_src 400 MHz */
	};
	vm_offset_t phy0, csid2, vfe2;
	uint32_t seen_rdi = 0, base = 0, seen_buf = 0;
	unsigned settle = 35u;	/* Android CAM_START_PHYDEV Settlecount */
	int ret = 0;

	pc_csiphy_mark("cphytest start: csiphy0 CPHY 3-lane -> CSID2");
	phy0 = ml_io_map_unmappable(PC_CSIPHY0_PA, 0x2000u, VM_WIMG_IO);
	csid2 = ml_io_map_unmappable(PC_CSID2_PA, 0x5e80u, VM_WIMG_IO);
	vfe2 = ml_io_map_unmappable(PC_VFE2_PA, 0x4000u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!phy0 || !csid2 || !vfe2 || !pc_bdistm || !pc_tlmm || !pc_cci[0] ||
	    !pc_camcc) {
		printf("PANDORA SLICEB: cphytest map failed phy0=%#llx csid2=%#llx "
		    "vfe2=%#llx\n", (unsigned long long)phy0,
		    (unsigned long long)csid2, (unsigned long long)vfe2);
		(void)pandora_log_sync();
		return;
	}
	pc_csiphy0_va = phy0;

	/* The slice-A clock bring-up enables PLL0 and reads MODE=0x20000105 at
	 * 4.216 s; the same register only reads 0xe0000005 (LOCK_DET) about 97 ms
	 * later. The v5 probe programmed the RCGs and branch enables inside that
	 * lock window, so every CBCR still reported halted and CSID2's reset never
	 * completed. Wait for LOCK_DET before touching any clock switch. */
	{
		uint32_t mode = 0;
		unsigned waited = 0;

		for (; waited < 300u; waited++) {
			mode = pc_rd(pc_camcc, 0x00u);
			if (mode & 0x80000000u)
				break;
			pc_sleep(1);
		}
		printf("PANDORA SLICEB: cphytest pll0 mode=%#x locked=%u wait_ms=%u\n",
		    mode, (mode & 0x80000000u) ? 1u : 0u, waited);
		(void)pandora_log_sync();
	}

	/* Clock/power tree the TPG path proved against CSID0. Without the CPAS and
	 * camnoc AHB clocks the CSID register file answers reads (AHB decode) but
	 * its reset FSM never runs, which is exactly the w84 CSID2 symptom
	 * (id readable, RST_CFG latched, INFO_RST_DONE never set). */
	pc_sliceb_infra_up("cphytest");

	/* v12 read-only instance map. The three CSID register files answer reads
	 * (equal HW_VERSION), so print the per-instance resources no earlier
	 * probe looked at: the head of each paired IFE window (the DT resolves
	 * every CSID's rt-wrapper-base to 0x151000, i.e. inside ife0's window,
	 * while ife1/ife2 have their own windows at 0x9171000/0x9191000), the
	 * two CAMNOC windows and the CPAS top page (CPAS reg-names
	 * cam_camnoc_rt/nrt/cam_cpas_top). Each IFE window read is gated on its
	 * main branch having cleared halt: a read into a still-powered-off block
	 * is a Synchronous External Abort (the TPG learned this on VFE0). */
	{
		static const struct { uint32_t pa; const char *name; } map[6] = {
			{ 0x9151000u, "ife0" }, { 0x9171000u, "ife1" },
			{ 0x9191000u, "ife2" }, { 0x9405000u, "camnoc_rt" },
			{ 0x9117000u, "camnoc_nrt" }, { 0x900b000u, "cpas_top" }
		};
		static const uint32_t gate[3] = { 0x21030u, 0x210acu, 0x21110u };

		for (unsigned i = 0; i < 6; i++) {
			vm_offset_t b = ml_io_map_unmappable(map[i].pa, 0x100u, VM_WIMG_IO);

			if (!b) {
				printf("PANDORA SLICEB: %s map failed\n", map[i].name);
				continue;
			}
			if (i < 3 && (pc_rd(pc_camcc, gate[i]) & 0x80000000u)) {
				printf("PANDORA SLICEB: %s @%#x SKIPPED (main branch halted "
				    "cbcr=%#x)\n", map[i].name, map[i].pa,
				    pc_rd(pc_camcc, gate[i]));
				continue;
			}
			printf("PANDORA SLICEB: %s @%#x = %#x %#x %#x\n", map[i].name,
			    map[i].pa, pc_rd(b, 0x0), pc_rd(b, 0x4), pc_rd(b, 0x8));
		}
		(void)pandora_log_sync();
	}

	/* The PHY's 0.9 V analog rail is a camera-gated RPMh regulator.
	 * DT `qcom,csiphy0@9523000`: csi-vdd-0p9-supply -> phandle 0x383 ->
	 * /soc/rsc@18900000/drv@2/rpmh-regulator-l3i-e0 (regulator-name
	 * pmh0110_i_l3, 880000-920000 uV, 151 mA), csi-vdd-1p2-supply ->
	 * phandle 0x40 -> rpmh-regulator-l1d-e0 (pmh0110_d_l1, 1.2 V, already
	 * enabled). The Android regulator class shows i_l3 DISABLED while the
	 * camera is closed, and neither w79..w83 nor this probe's clock path
	 * votes it. Without it the PHY keeps its register file readable over
	 * AHB but cannot bring the lanes up. Vote it before touching the PHY. */
	/* No PMIC rail writes here. Static review (see CAMERA_W84 §20) shows
	 * pmh0110_i_l3 is a dynamic-domain rail whose TCS payloads are packed and
	 * change every second; an earlier session was stopped from writing it.
	 * Trials without this vote kept SpringBoard at 1 exec; every trial that
	 * voted it re-exec'd SpringBoard ~20 times. The PHY's 0.9 V domain must be
	 * handled by the proper domain vote, not a raw LDO write. */
	/* Clock state copied from the streaming golden dump. The PLL0 is not
	 * touched: L_VAL lives at 0x10 (0x0044003e) and USER_CTL at 0x18
	 * (0x840f); w80 wrote 0x8608 into 0x10, which is not a clock control. */
	for (unsigned i = 0; i < 2; i++) {
		uint32_t cmd = pc_rd(pc_camcc, rcgs[i][0]);
		pc_wr(pc_camcc, rcgs[i][0] + 4u, rcgs[i][1]);
		pc_wr(pc_camcc, rcgs[i][0], (cmd & ~0x80000000u) | 0x3u);
		for (unsigned k = 0; k < 50; k++) {
			if (!(pc_rd(pc_camcc, rcgs[i][0]) & 0x1u))
				break;
			pc_sleep(1);
		}
		printf("PANDORA SLICEB: cphytest rcg%#x cmd=%#x cfg=%#x\n", rcgs[i][0],
		    pc_rd(pc_camcc, rcgs[i][0]), pc_rd(pc_camcc, rcgs[i][0] + 4u));
	}
	pc_wr(pc_camcc, PC_CSIPHY0_CLK_CBCR,
	    pc_rd(pc_camcc, PC_CSIPHY0_CLK_CBCR) | PC_CBCR_ENABLE);
	/* cam_cc_csid_csiphy_rx_clk is the CSID-side gate of cphy_rx_clk_src and
	 * appears in the CSID2 DT clock list ("csiphy_rx_clk"). Mainline
	 * camcc-sm8750 registers it at 0x10020; every Canoe offset is that value
	 * +0x10000 (camcc-canoe.ko contains no 0x1xxxx register constants), so
	 * the Canoe register is 0x20020. Without it the CSID's PHY interface is
	 * not clocked even though csid_clk itself is running. */
	pc_wr(pc_camcc, 0x20020u, pc_rd(pc_camcc, 0x20020u) | PC_CBCR_ENABLE);
	pc_wr(pc_camcc, 0x212bcu,
	    pc_rd(pc_camcc, 0x212bcu) | PC_CBCR_ENABLE);
	(void)pc_wait_branch_on("csiphy0", PC_CSIPHY0_CLK_CBCR);
	(void)pc_wait_branch_on("csid_csiphy_rx", 0x20020u);
	(void)pc_wait_branch_on("csid", 0x212bcu);
	printf("PANDORA SLICEB: cphytest clocks csiphy0=%#x csid_rx=%#x csid=%#x "
	    "core_ahb=%#x\n", pc_rd(pc_camcc, PC_CSIPHY0_CLK_CBCR),
	    pc_rd(pc_camcc, 0x20020u), pc_rd(pc_camcc, 0x212bcu),
	    pc_rd(pc_camcc, PC_CORE_AHB_CBCR));
	/* Bounded confirmation that the halt bit actually cleared; a halted
	 * branch means CSID's reset will never acknowledge (v5 result). */
	for (unsigned k = 0; k < 3; k++) {
		uint32_t off = (k == 0) ? PC_CSIPHY0_CLK_CBCR :
		    ((k == 1) ? 0x20020u : 0x212bcu);
		unsigned ms = 0;

		for (; ms < 100u; ms++) {
			if (!(pc_rd(pc_camcc, off) & 0x80000000u))
				break;
			pc_sleep(1);
		}
		printf("PANDORA SLICEB: cphytest branch%#x halt_clear_ms=%u cbcr=%#x\n",
		    off, ms, pc_rd(pc_camcc, off));
	}
	(void)pandora_log_sync();

	/* Stage 19: clocks only. No PHY, no sensor power, no CSID. */
	if (pc_csiphy == 19u) {
		printf("PANDORA SLICEB: cphytest stage19 done (clocks only)\n");
		(void)pandora_log_sync();
		return;
	}

	/* Vendor 2.4.0 order: reset asserted, common registers, per-lane 3-phase
	 * table then the data-rate table at the same lane offset, lane enable,
	 * and a 3-phase reset release writing 0x0E (not the D-PHY 0x02). */
	pc_wr(phy0, 0x1000u, 0x01u);
	delay(20);
	/* Vendor start path polls the refgen status (0x1184, bit 7) after
	 * enable_hw and before program_common_registers; configuring a PHY whose
	 * reference generator is not up would silently lose the lane writes. */
	{
		uint32_t refgen = 0;
		unsigned waited = 0;

		for (; waited < 100u; waited++) {
			refgen = pc_rd(phy0, 0x1184u);
			if (refgen & 0x80u)
				break;
			pc_sleep(1);
		}
		printf("PANDORA SLICEB: cphytest refgen=%#x ready=%u wait_ms=%u\n",
		    refgen, (refgen & 0x80u) ? 1u : 0u, waited);
		(void)pandora_log_sync();
	}
	pc_wr(phy0, 0x1084u, 0x00u);
	pc_wr(phy0, 0x108Cu, 0x0Eu);
	pc_wr(phy0, 0x101Cu, 0x7Au);
	pc_wr(phy0, 0x1018u, 0x01u);
	pc_wr(phy0, PC_CSIPHY_V240_LANE_EN, 0x2Au);	/* v70: v65 lane enable */
	for (unsigned l = 0; l < 3; l++) {
		uint32_t off = lane_off[l];
		for (unsigned i = 0; i < PC_CSIPHY_3PH_BASE_REGS_N; i++) {
			const struct pc_csiphy_3ph_reg *r = &pc_csiphy_3ph_base_regs[i];
			pc_wr(phy0, off + r->addr, r->val);
			if (r->delay_us)
				delay(r->delay_us);
		}
		for (unsigned i = 0; i < PC_CSIPHY_3PH_4P0G_REGS_N; i++) {
			const struct pc_csiphy_3ph_reg *r = &pc_csiphy_3ph_4p0g_regs[i];
			uint32_t val = r->val;
			if (r->type == 1u)
				val = settle & 0xffu;
			else if (r->type == 2u)
				val = (settle >> 8) & 0xffu;
			pc_wr(phy0, off + r->addr, val);
			if (r->delay_us)
				delay(r->delay_us);
		}
	}
	pc_wr(phy0, PC_CSIPHY_V240_LANE_EN, 0x2Au);	/* v70: v65 lane enable */
	/* v27: do NOT run Force AON EQ here. Two complete Android dumps contain
	 * zero AON Offset/Val write records and retain the base-table values
	 * (lane+0x94 = 0x0d, +0x90 = 0x02). v26's forced sequence changed these
	 * to 0x07/0x0f and was the only source of the artificial 0x13 trio state. */
	/* v25: vendor csiphy_irq_reg_2_4_0 - cam_csiphy_cphy_irq_config() writes
	 * these eleven 0x102C..0x1054 registers TWICE before the reset release
	 * (the whole set read 0xff/0xfb/0x7f/0xef, i.e. IRQ sources ENABLED).
	 * Slice A masked this exact window to 0 (CTRL11..21=0) and never
	 * unmasked it; the C-PHY BIST status registers (lane+0x144) and the lane
	 * event paths live in this domain, which explains the BIST=0 readings. */
	{
		static const struct { uint32_t addr; uint32_t val; } irq[11] = {
			{ 0x102Cu, 0xffu }, { 0x1030u, 0xffu }, { 0x1034u, 0xfbu },
			{ 0x1038u, 0xffu }, { 0x103Cu, 0x7fu }, { 0x1040u, 0xffu },
			{ 0x1044u, 0xffu }, { 0x1048u, 0xefu }, { 0x104Cu, 0xffu },
			{ 0x1050u, 0xffu }, { 0x1054u, 0xffu },
		};
		for (unsigned pass = 0; pass < 2; pass++) {
			for (unsigned k = 0; k < 11; k++) {
				pc_wr(phy0, irq[k].addr, irq[k].val);
				if (k == 10)
					delay(100);	/* vendor: 0x64 us on the last entry */
			}
		}
		printf("PANDORA SLICEB: cphytest v25 irq window enabled "
		    "(0x102C..0x1054 x2 passes)\n");
		(void)pandora_log_sync();
	}
	pc_wr(phy0, 0x1000u, 0x0Eu);
delay(10);
	printf("PANDORA SLICEB: cphytest phy ctrl0=%#x lane_en=%#x ctrl6=%#x "
	    "ctrl7=%#x common108c=%#x\n", pc_rd(phy0, 0x1000u),
	    pc_rd(phy0, PC_CSIPHY_V240_LANE_EN), pc_rd(phy0, 0x1018u),
	    pc_rd(phy0, 0x101Cu), pc_rd(phy0, 0x108Cu));
	pc_sliceb_cphy_phy_status(phy0, "before-stream");

	/* v16: Android order. The sensor's streaming state is volatile across a
	 * stream-off/on cycle (v13/v14: the whole register block reverts to the
	 * standby defaults) AND a second table replay cannot restore it (v15:
	 * ~6944 acked writes still left the standby values - the sensor accepts
	 * CCI configuration once per power-up). Android streams exactly ONCE per
	 * CAM_START, so the probe must too: arm the CSID FIRST (sensor-independent:
	 * v11/v12 showed CSID0/CSID2 resets ack with no sensor work at all), then
	 * power the sensors up, perform the v30 probe-cycle experiment, and replay
	 * the table once; its tail turns the stream on for the one sample window. */
	/* v39: v38 proved the C-PHY type bit was required but also showed the
	 * working input is PHY_NUM_SEL=1, not 0: the primary cphy0 arm stayed
	 * silent while the v24 fallback "cphy1/0x210" produced
	 * rdi=0x4851010, sof=1, rx_irq=0x10007077 on real sensor data.
	 * Adopt 0x01102102 = PHY_NUM_SEL 1 + PHY_TYPE_SEL 1 (C-PHY). */
	base = pc_sliceb_arm(csid2, 0x01102102u);
	pc_rx_cfg0_report(csid2, "cphytest post-arm");
	pc_rdi_irq_report(csid2, "cphytest post-arm");
	/* v42: arm the paired VFE2 WM before the sensor table reaches its
	 * stream-on tail, so the RDI address is committed before the first
	 * frame. Prefill lets the readback distinguish DMA from stale bytes. */
	if (base && pc_frame_va) {
		volatile uint32_t *fb = (volatile uint32_t *)pc_frame_va;

		for (unsigned i = 0; i < PC_CAM_FRAME_BYTES / 4; i++)
			fb[i] = 0xa5a5a5a5u;
		clean_dcache64(pc_frame_pa, PC_CAM_FRAME_BYTES, TRUE);
		pc_sliceb_vfe2_arm(vfe2);
		pc_wr(csid2, 0x114u, 0x100u); /* RUP_CMD: RDI0 register update */
		pc_wr(csid2, 0x118u, 0x100u); /* AUP_CMD: RDI0 address update */
		pc_wr(csid2, 0x11cu, 0x1u);   /* RUP_AUP_CMD: trigger both */
	} else {
		printf("PANDORA SLICEB: v42 VFE2 skipped base=%#x frame_va=%#llx\n",
		    base, (unsigned long long)pc_frame_va);
		(void)pandora_log_sync();
	}
	/* Liveness probe: a silent 0x180 with 0x0 here means the block is not
	 * clocked/powered, which is what v6 showed. */
	printf("PANDORA SLICEB: cphytest csid2 id=%#x rst_cfg=%#x top_irq=%#x\n",
	    pc_rd(csid2, 0x0u), pc_rd(csid2, 0x108u), pc_rd(csid2, 0x180u));
	(void)pandora_log_sync();
	pc_sliceb_cphy_phy_status(phy0, "after-arm");
	if (base) {
		if (!pc_sensor_power_up()) {
			int cleanup = pc_sensor_power_down_probe_pair();
			printf("PANDORA SLICEB: v30 initial sensor bring-up failed; "
			    "cleanup=%d; abort\n", cleanup);
			(void)pandora_log_sync();
			return;
		}
		pc_sleep(20);
		/* v30: the vendor probe trace shows a real power cycle. This bring-up
		 * also powers tele, so the paired helper shuts down both sensor paths;
		 * levels that additionally power front/ultra skip this experiment. */
		if (pc_level >= 3u) {
			printf("PANDORA SLICEB: v30 probe cycle skipped pc_level=%u\n",
			    pc_level);
		} else {
			int cycle_err = pc_sensor_power_down_probe_pair();
			if (cycle_err) {
				unsigned recovery = pc_sensor_power_up();
				printf("PANDORA SLICEB: v30 cycle failed err=%d recovery=%s; "
				    "abort table replay\n", cycle_err,
				    recovery ? "ok" : "failed");
				(void)pandora_log_sync();
				return;
			}
			pc_sleep(5);
			if (!pc_sensor_power_up()) {
				int cleanup = pc_sensor_power_down_probe_pair();
				printf("PANDORA SLICEB: v30 second sensor bring-up failed; "
				    "cleanup=%d; abort table replay\n", cleanup);
				(void)pandora_log_sync();
				return;
			}
			pc_sleep(20);
		}
		/* v29: the Android power-up capture (W84 33) shows the vendor
		 * sensor driver performs a CPAS "Main/AON camera select" before
		 * every power-up: __csiphy_cpas_configure_for_main_or_aon
		 * "Selecting MainCamera over AON Camera". The disassembled
		 * sequence (vendor-aon-disasm/) is a read-modify-write of the
		 * AON phy's aon_cam_select registers: offset 0x1E0/0x1E4 with
		 * cam_sel_mask BIT(0) and mclk_sel_mask BIT(8) - Select Main
		 * CLEARS both bits, Release to AON SETS them. The AON phy for
		 * the wide camera is csiphy index 2 (DT cell-index 2,
		 * qcom,csiphy2@9527000). The iOS probe never touched this
		 * routing: with the AON domain holding the PHY/mclk mux, main
		 * camera data cannot reach CSID - exactly the "all configs
		 * correct but no data on the wire" symptom. Replicate the
		 * Select-Main RMW on csiphy2 (and log csiphy0's value too for
		 * comparison) right after power_up, before the table replay. */
		{
			vm_offset_t aon2 = ml_io_map_unmappable(0x09527000u, 0x2000u,
			    VM_WIMG_IO);

			if (!aon2) {
				printf("PANDORA SLICEB: v29 aon phy2 map failed\n");
			} else {
				uint32_t sel0 = pc_rd(aon2, 0x1E0u);
				uint32_t sel1 = pc_rd(aon2, 0x1E4u);

				printf("PANDORA SLICEB: v29 aon2 sel before "
				    "1E0=%#x 1E4=%#x\n", sel0, sel1);
				(void)pandora_log_sync();
				pc_wr(aon2, 0x1E0u, sel0 & ~(0x1u | 0x100u));
				pc_wr(aon2, 0x1E4u, sel1 & ~(0x1u | 0x100u));
				printf("PANDORA SLICEB: v29 aon2 sel after "
				    "1E0=%#x 1E4=%#x (cam+mclk cleared)\n",
				    pc_rd(aon2, 0x1E0u), pc_rd(aon2, 0x1E4u));
				(void)pandora_log_sync();
			}
		}
		pc_csiphy_mark("cphytest full sensor table replay (single pass)");
		pc_sensor_apply_wide_v34("wide-cphytest", 0u);
		(void)pandora_log_sync();
		/* v44: OVX10500U stream-control block. Android's live snapshot has
		 * 0x4608=0x00 and 0x4609=0x04; the trace-derived wide table never
		 * writes either register. Force the observed values after the replay
		 * so a missing frame-end enable cannot hide behind sensor defaults. */
		printf("PANDORA SLICEB: v44 pre-stream 0103=%#x 4608=%#x 4609=%#x\n",
		    pc_sliceb_rd8(0x0103u, &ret), pc_sliceb_rd8(0x4608u, &ret),
		    pc_sliceb_rd8(0x4609u, &ret));
		(void)pandora_log_sync();
		pc_sliceb_wprobe(0x4608u, 0x0000u, 1u, "v44-fs-enable");
		pc_sliceb_wprobe(0x4609u, 0x0004u, 1u, "v44-fe-enable");
		printf("PANDORA SLICEB: v44 post-stream 4608=%#x 4609=%#x\n",
		    pc_sliceb_rd8(0x4608u, &ret), pc_sliceb_rd8(0x4609u, &ret));
		(void)pandora_log_sync();
		pc_sleep(30);
		/* v37: sensor is streaming now; refresh the PHY that was armed 6 s
		 * earlier, then let the existing samplers observe the result. */
		/* v64: sensor is streaming; do NOT reset PHY here. v37-v63 reset it
		 * at the first-frame boundary and every version only saw a transient
		 * trio. Keep the CSID/VFE2 rearm below. */
		printf("PANDORA SLICEB: v64 skip post-stream PHY rearm (settle=%u)\n",
		    settle);
		/* pc_csiphy0_rearm(phy0, settle); */
		(void)pandora_log_sync();
		/* v46: the CSID RDI was armed ~6 s before the sensor's stream-on
		 * tail. A receiver held idle that long may latch a stale RX error
		 * state or park its packet FSM; refreshing the PHY alone did not
		 * produce an EOF. Re-arm the whole CSID RDI after the sensor is
		 * actually transmitting, then re-arm VFE2 so the WM address and
		 * RUP/AUP commit happen against the live stream. Clear the sticky
		 * RX IRQ immediately before the sampler so any error seen there is
		 * generated by the post-stream configuration, not by the 6 s idle
		 * window. */
		base = pc_sliceb_arm(csid2, 0x01102102u);
		if (base) {
			pc_wr(csid2, 0x1b8u, 0xffffffffu); /* RX IRQ clear */
			pc_wr(csid2, 0x1a8u, 0x10000u);    /* RDI0 BUF_DONE clear */
			pc_sliceb_vfe2_arm(vfe2);
			pc_wr(csid2, 0x114u, 0x100u);
			pc_wr(csid2, 0x118u, 0x100u);
			pc_wr(csid2, 0x11cu, 0x1u);
		}
	printf("PANDORA SLICEB: v46 post-stream rearm base=%#x rx=%#x "
	    "rdi=%#x top=%#x\n", base, pc_rd(csid2, 0x1b0u),
	    pc_rd(csid2, 0x224u), pc_rd(csid2, 0x180u));
	pc_rx_cfg0_report(csid2, "cphytest post-rearm");
	pc_rdi_irq_report(csid2, "cphytest post-rearm");
	(void)pandora_log_sync();
		pc_sleep(50);
		pc_wr(csid2, 0x1b8u, 0xffffffffu); /* clear any startup/arming error */
		(void)pandora_log_sync();
		printf("PANDORA SLICEB: cphytest sensor 0100=%#x 0000=%#x "
		    "4600=%#x 4800=%#x frame=%#x/%#x\n", pc_sliceb_rd8(0x0100u, &ret),
		    pc_sliceb_rd8(0x0000u, &ret), pc_sliceb_rd8(0x4600u, &ret),
		    pc_sliceb_rd8(0x4800u, &ret),
		    pc_sliceb_rd16(0x034Cu, &ret), pc_sliceb_rd16(0x034Eu, &ret));
		(void)pandora_log_sync();
		/* v28: the Android live-read (W84 31.2) showed the streaming trio
		 * registers hold a TRANSIENT activity value (0x5, gone within one
		 * shell round-trip) and status0 reads 0x67 while data flows. The
		 * v13 sampler slept 100 ms between samples - long enough to miss
		 * the transient entirely, so its all-zero readings prove nothing
		 * about arrival. Burst-sample with NO sleeps right after the
		 * replay tail (the stream-on write is the last table entry) and
		 * keep a peak latch; then report whether ANY sample caught
		 * activity. */
		{
			uint32_t peak_t0 = 0, peak_t1 = 0, peak_t2 = 0, peak_s0 = 0;

			for (unsigned s = 0; s < 64u; s++) {
				uint32_t t0 = pc_rd(phy0, 0x0358u), t1 = pc_rd(phy0, 0x0758u),
				    t2 = pc_rd(phy0, 0x0B58u), s0 = pc_rd(phy0, 0x0340u);

				peak_t0 |= t0; peak_t1 |= t1; peak_t2 |= t2; peak_s0 |= s0;
				if ((s & 7u) == 7u) {
					printf("PANDORA SLICEB: v28 burst s%u trio=%#x/%#x/%#x "
					    "st0=%#x peak=%#x/%#x/%#x/%#x\n", s, t0, t1, t2, s0,
					    peak_t0, peak_t1, peak_t2, peak_s0);
					(void)pandora_log_sync();
					pc_sleep(1);	/* ~1 ms only every 8 samples */
				}
			}
			printf("PANDORA SLICEB: v28 burst done peak trio=%#x/%#x/%#x "
			    "st0=%#x activity=%s\n", peak_t0, peak_t1, peak_t2, peak_s0,
			    (peak_t0 || peak_t1 || peak_t2 || (peak_s0 != 0x6u &&
			    peak_s0 != 0x0u)) ? "SEEN" : "NONE");
			(void)pandora_log_sync();
		}
		/* v28: dump the sensor's MIPI output control domains after the
		 * replay - if the sensor is actually transmitting, its output
		 * enable chain (0x0100 stream, 0x3106/0x4800 access+lane control,
		 * 0x0114 lane count) reads back configured. Comparing these
		 * against the Android table entries separates "CCI accepted but
		 * sensor never transmitted" (W84 31.3 suspicion 1) from a PHY-side
		 * receive failure. */
		{
			printf("PANDORA SLICEB: v28 mipi-ctl 0100=%#x 0101=%#x 0114=%#x "
			    "3106=%#x 4800=%#x\n", pc_sliceb_rd8(0x0100u, &ret),
			    pc_sliceb_rd8(0x0101u, &ret), pc_sliceb_rd8(0x0114u, &ret),
			    pc_sliceb_rd8(0x3106u, &ret), pc_sliceb_rd8(0x4800u, &ret));
			printf("PANDORA SLICEB: v28 pll 0300=%#x 0301=%#x 0302=%#x "
			    "0303=%#x 0304=%#x 0305=%#x\n", pc_sliceb_rd8(0x0300u, &ret),
			    pc_sliceb_rd8(0x0301u, &ret), pc_sliceb_rd8(0x0302u, &ret),
			    pc_sliceb_rd8(0x0303u, &ret), pc_sliceb_rd8(0x0304u, &ret),
			    pc_sliceb_rd8(0x0305u, &ret));
			(void)pandora_log_sync();
		}
		/* v35: Android stream-state witness block. With the native camera
		 * open on the wide sensor we read 0x0308=0x02, 0x0309=0x02,
		 * 0x0316=0x38, 0x4811=0xff, 0x4813=0x10; v34 only sampled
		 * 0x0300..0x0305, so these witness registers were never compared.
		 * Read the same block after the replay to test whether the sensor's
		 * PLL/stream-status domain agrees with Android's. */
		{
			static const uint16_t addrs[] = {
				0x0102u, 0x0103u, 0x0308u, 0x0309u, 0x0316u, 0x3288u,
				0x3501u, 0x4603u, 0x4608u, 0x4811u, 0x4813u, 0x4818u
			};
			uint32_t vals[sizeof(addrs) / sizeof(addrs[0])];

			for (unsigned i = 0; i < sizeof(addrs) / sizeof(addrs[0]); i++)
				vals[i] = pc_sliceb_rd8(addrs[i], &ret);
			printf("PANDORA SLICEB: v35 sensor-status");
			for (unsigned i = 0; i < sizeof(addrs) / sizeof(addrs[0]); i++)
				printf(" %#x=%#x", addrs[i], vals[i]);
			printf("\n");
			(void)pandora_log_sync();
		}
		/* v17 read-only physical-link dump, taken INSIDE the stream window.
		 * v16 closed the CSID and sensor-register questions (CSID acks at
		 * 4.3 s with no sensor work; the single replay holds the Android PLL
		 * values), yet the C-PHY lanes read 0. Dump the link evidence no
		 * earlier probe captured: the TLMM state of mclk(89)/reset(106)/
		 * analog(107)/vaf(116) - CTL word then IO word (IO bit1 = sampled
		 * input); the per-lane CSIPHY status window 0x140..0x16c; and the
		 * sensor's frame-size / mode blocks 0x0340..0x034f, 0x0100..0x010f. */
		{
			static const struct { unsigned gpio; const char *name; } gpios[4] = {
				{ 89u, "mclk" }, { 106u, "rst" }, { 107u, "ana" }, { 116u, "vaf" } };
			static const uint32_t lanes[3] = { 0x0200u, 0x0600u, 0x0A00u };

			for (unsigned i = 0; i < 4; i++) {
				uint32_t off = gpios[i].gpio * 0x1000u;

				printf("PANDORA SLICEB: gpio%u %s ctl=%#x io=%#x\n",
				    gpios[i].gpio, gpios[i].name, pc_rd(pc_tlmm, off),
				    pc_rd(pc_tlmm, off + 4u));
			}
			for (unsigned i = 0; i < 3; i++) {
				printf("PANDORA SLICEB: lane%u st:", i);
				for (uint32_t off = 0x140u; off <= 0x180u; off += 4u)
					printf(" +%#x=%#x", off, pc_rd(phy0, lanes[i] + off));
				printf("\n");
			}
			printf("PANDORA SLICEB: sensor 034x:");
			for (unsigned r = 0x0340u; r <= 0x034fu; r++)
				printf(" %#x", pc_sliceb_rd8(r, &ret));
			printf("\nPANDORA SLICEB: sensor 010x:");
			for (unsigned r = 0x0100u; r <= 0x010fu; r++)
				printf(" %#x", pc_sliceb_rd8(r, &ret));
			printf("\n");
			(void)pandora_log_sync();
		}
		/* v13 read-only RX sampler: sample the receive-side state during the
		 * stream window so a silent poll leaves per-sample evidence instead
		 * of one aggregate zero. All reads; the trio/IRQ status registers
		 * accumulate regardless of the PHY IRQ mask (CTRL11..21=0 only gates
		 * the IRQ output, not the status). The sampler reports the sensor
		 * PLL/frame-size registers per sample (v14). */
		for (unsigned s = 0; s < 8; s++) {
			printf("PANDORA SLICEB: cphytest s%u top=%#x rx=%#x rdin=%#x "
			    "rdinm=%#x rdic=%#x rdist=%#x "
			    "pkt=%#x/%#x/%#x trio=%#x/%#x/%#x pll=%#x/%#x/%#x "
			    "size=%#x/%#x\n", s,
			    pc_rd(csid2, 0x180u), pc_rd(csid2, 0x1b0u),
			    pc_rd(csid2, 0x224u), pc_rd(csid2, 0x228u),
			    pc_rd(csid2, 0x22cu), pc_rd(csid2, base + 0x4u),
			    pc_rd(csid2, 0x160u),
			    pc_rd(csid2, 0x164u), pc_rd(csid2, 0x168u),
			    pc_rd(phy0, 0x0358u),
			    pc_rd(phy0, 0x0758u), pc_rd(phy0, 0x0B58u),
			    pc_sliceb_rd8(0x0301u, &ret), pc_sliceb_rd8(0x0304u, &ret),
			    pc_sliceb_rd8(0x0305u, &ret), pc_sliceb_rd8(0x034Cu, &ret),
			    pc_sliceb_rd8(0x034Du, &ret));
			(void)pandora_log_sync();
			pc_sleep(100);
		}
		/* Clear the stale RDI0 buffer-done latch so the poll below reports
		 * only frames that complete during the v42 capture window. */
		pc_wr(csid2, 0x1a8u, 0x10000u);
		seen_rdi = pc_sliceb_poll(csid2, 800, NULL, &seen_buf);
		/* v92: if the first window saw no input event at all, cycle the
		 * sensor and replay once more. The v30 cycle above already proves the
		 * sensor accepts one configuration per power-up; a second power-up
		 * should accept a second one. Diagnostic recovery attempt: on a
		 * successful first window this block does nothing. */
		if (!(seen_rdi & (PC_RDIN_INPUT_SOF | PC_RDIN_INPUT_EOF)) && pc_level < 3u) {
			int down = pc_sensor_power_down_probe_pair();
			unsigned up = 0;
			uint32_t retry_rdi = 0, retry_buf = 0;

			if (!down) {
				pc_sleep(20);
				up = pc_sensor_power_up();
				pc_sleep(20);
			}
			printf("PANDORA SLICEB: v92 retry cycle down=%d up=%u\n", down, up);
			(void)pandora_log_sync();
			if (!down && up) {
				pc_sensor_apply_wide_v34("wide-v92-retry", 0u);
				base = pc_sliceb_arm(csid2, 0x01102102u);
				if (base) {
					pc_wr(csid2, 0x1b8u, 0xffffffffu);
					pc_wr(csid2, 0x1a8u, 0x10000u);
					pc_sliceb_vfe2_arm(vfe2);
					pc_wr(csid2, 0x114u, 0x100u);
					pc_wr(csid2, 0x118u, 0x100u);
					pc_wr(csid2, 0x11cu, 0x1u);
				}
				retry_rdi = pc_sliceb_poll(csid2, 800, NULL, &retry_buf);
				printf("PANDORA SLICEB: v92 retry result base=%#x rdi=%#x "
				    "buf=%#x\n", base, retry_rdi, retry_buf);
				(void)pandora_log_sync();
			}
		}
		/* v91: count SOF observations over a longer window instead of only
		 * OR-ing the latch, and capture the first/last RX error signatures.
		 * Additive logging only: no register value, arm order or existing
		 * timing is modified. */
		{
			unsigned edges = 0, prev = 0, samples = 1500;
			uint32_t rx_first = 0, rx_last = 0;

			for (unsigned k = 0; k < samples; k++) {
				uint32_t st = pc_rd(csid2, 0x224u);
				unsigned sof = (st & PC_RDIN_INPUT_SOF) ? 1u : 0u;

				if (sof && !prev)
					edges++;
				prev = sof;
				if (!rx_first)
					rx_first = pc_rd(csid2, 0x1b0u);
				rx_last = pc_rd(csid2, 0x1b0u);
				pc_sleep(1);
			}
			printf("PANDORA SLICEB: v91 events sof_edges=%u sof_last=%u "
			    "rx_first=%#x rx_last=%#x\n", edges, prev, rx_first, rx_last);
			(void)pandora_log_sync();
		}
		printf("PANDORA SLICEB: v42 VFE2 post-poll buf_done=%#x wm=%#x/%#x/%#x\n",
		    seen_buf, pc_rd(vfe2, 0x2c00u), pc_rd(vfe2, 0x2c04u),
		    pc_rd(vfe2, 0x2c08u));
		(void)pandora_log_sync();
		/* payload gate (draft): only consume this buffer as P6 data when
		 * the cleared-window re-read sees no new PAYLOAD_CRC and a zero,
		 * non-moving total_crc_err. TPG P6 earlier stays ungated: it is
		 * the pre-gate positive control for the RDI/WM write path. */
		int sensor_payload_ok = pc_payload_gate(csid2, "sensor-p6");
		if (!sensor_payload_ok && pc_frame_va) {
			printf("PANDORA SLICEB: v42 frame SKIP payload_gate=FAIL "
			    "(P6 data not consumed)\n");
			(void)pandora_log_sync();
		} else if (pc_frame_va) {
			volatile uint32_t *fb = (volatile uint32_t *)pc_frame_va;
			unsigned n_a5 = 0, n_other = 0, first_idx = 0;
			uint32_t first_other = 0;

			pc_dcache_invalidate(pc_frame_va, PC_CAM_FRAME_BYTES);
			for (unsigned i = 0; i < 0x100000u / 4u; i++) {
				uint32_t w = fb[i];

				if (w == 0xa5a5a5a5u)
					n_a5++;
				else {
					if (!n_other) {
						first_idx = i;
						first_other = w;
					}
					n_other++;
				}
			}
			printf("PANDORA SLICEB: v42 frame first=%#x/%#x/%#x/%#x "
			    "a5=%u other=%u first_other=%#x@%u\n", fb[0], fb[1],
			    fb[2], fb[3], n_a5, n_other, first_other, first_idx);
			(void)pandora_log_sync();
			pc_wr(vfe2, 0x2c00u, 0x0u); /* stop VFE2 WM after one look */
		}

		/* v24: re-sweep the RX_CFG0 mux candidates INSIDE the stream window.
		 * The w52-era sweep (phy 0/1 x lane_assign 0x210/0x0139) ran while
		 * CSID2's reset never acked, i.e. the RX was dead for every
		 * candidate - the sweep proved nothing. The reset is fixed now and
		 * the sensor streams continuously (single table replay), so each
		 * candidate gets a fresh arm (reset acked per candidate) + 300 ms
		 * poll while real C-PHY data is flowing. */
		pc_csiphy_mark("cphytest v24 RX_CFG0 mux re-sweep (reset fixed, sensor streaming)");
		{
			static const struct { uint32_t cfg; const char *name; } cands[6] = {
				{ 0x01002102u, "cphy0/0x210" }, { 0x01102102u, "cphy1/0x210" },
				{ 0x01102102u, "phy1/0x210" }, { 0x00002102u, "phy0/0x210" },
				{ 0x00101392u, "phy1/0x0139" }, { 0x00001392u, "phy0/0x0139" },
			};

			for (unsigned i = 0; i < 6; i++) {
				uint32_t b = pc_sliceb_arm(csid2, cands[i].cfg);

				if (!b) {
					printf("PANDORA SLICEB: v24 %s arm FAILED (rst_done=0)\n",
					    cands[i].name);
					continue;
				}
				uint32_t seen = pc_sliceb_poll(csid2, 300, NULL, NULL);
				printf("PANDORA SLICEB: v24 %s rdi=%#x sof=%u eof=%u "
				    "rx_irq=%#x rdin=%#x\n", cands[i].name, seen,
				    (seen & PC_RDIN_INPUT_SOF) ? 1u : 0u,
				    (seen & PC_RDIN_INPUT_EOF) ? 1u : 0u,
				    pc_rd(csid2, 0x1b0u), pc_rd(csid2, 0x224u));
				(void)pandora_log_sync();
			}
		}
	}
	pc_sliceb_cphy_phy_status(phy0, "after-poll");
	printf("PANDORA SLICEB: cphytest RESULT rdi=%#x rup=%u buf_done=%#x "
	    "arm=%#x rx_irq=%#x frame_done_irq=none\n", seen_rdi,
	    (seen_rdi & PC_RDIN_RUP_DONE) ? 1u : 0u, seen_buf, base,
	    pc_rd(csid2, 0x1b0u));
	(void)pandora_log_sync();

	/* v19 TPG-mux bisect, dual test. v18 retargeted CSID2's RX to tpg2 but
	 * stayed silent while CSID0 proved the same mux at w41 - the v18 attempt
	 * skipped the AUP/RUP strobes that pc_sliceb_arm fires AFTER RX_CFG0.
	 * This round runs BOTH instances with the full proven sequence:
	 *   - CSID0 positive control: reset -> tpg2 config -> RX_CFG0=0x38032103
	 *     -> RDI0 latch -> AUP/RUP -> poll (w41 expected SOF);
	 *   - CSID2 retry: the same full sequence on CSID2 (no reset repeat; the
	 *     reset already acked at arm time). */
	pc_csiphy_mark("cphytest v19 TPG-mux dual test (CSID0 control + CSID2 retry)");
	{
		vm_offset_t tpg2 = ml_io_map_unmappable(PC_TPG2_PA, 0x400u, VM_WIMG_IO);
		uint32_t tv = tpg2 ? pc_rd(tpg2, 0x0u) : 0u;

		if (!tpg2) {
			printf("PANDORA SLICEB: tpg2 map failed (bisect skipped)\n");
		} else if (tv != 0x20040000u) {
			printf("PANDORA SLICEB: tpg2 hwver=%#x unexpected (bisect skipped)\n",
			    tv);
		} else {
			static const struct { uint32_t pa; const char *name; } inst[2] = {
				{ 0x09253000u, "csid0" }, { 0x09273000u, "csid2" } };

			printf("PANDORA SLICEB: tpg2 hwver=%#x (2.4.0)\n", tv);
			/* v20: the TPG path's S9 step - enable the GCC camera hf/sf AXI
			 * bridge BEFORE streaming. pc_tpg_p0_bringup does this between
			 * the CAMCC tree and every successful TPG->CSID stream (w41);
			 * the cphytest path never did, which is the one remaining
			 * environment difference the v19 dual test had vs w41. */
			vm_offset_t gccaxi = ml_io_map_unmappable(PC_GCC_CAM_AXI_PA,
			    0x1000u, VM_WIMG_IO);

			if (gccaxi) {
				uint32_t hf = pc_rd(gccaxi, PC_GCC_HF_AXI_OFF);
				uint32_t sf = pc_rd(gccaxi, PC_GCC_SF_AXI_OFF);

				pc_wr(gccaxi, PC_GCC_HF_AXI_OFF, hf | PC_CBCR_ENABLE);
				pc_wr(gccaxi, PC_GCC_SF_AXI_OFF, sf | PC_CBCR_ENABLE);
				printf("PANDORA SLICEB: gcc cam-axi hf %#x->%#x sf "
				    "%#x->%#x\n", hf, pc_rd(gccaxi, PC_GCC_HF_AXI_OFF),
				    sf, pc_rd(gccaxi, PC_GCC_SF_AXI_OFF));
				(void)pandora_log_sync();
			} else {
				printf("PANDORA SLICEB: gcc cam-axi map failed\n");
			}
			pc_wr(tpg2, PC_TPG_CTRL_CMD, PC_TPG_CMD_HW_RESET);
			pc_sleep(1);
			pc_wr(tpg2, 0x68u, 0x0u);         /* VC_0_CFG0: continuous */
			pc_wr(tpg2, 0x6cu, 0x12345678u);  /* VC_0_LSFR_SEED */
			pc_wr(tpg2, 0x70u, 0x442u);       /* VC_0_HBI_CFG */
			pc_wr(tpg2, 0x74u, 0x30u);        /* VC_0_VBI_CFG */
			pc_wr(tpg2, 0x78u, 0xa00u);       /* VC_0_COLOR_BARS_CFG */
			pc_wr(tpg2, 0x7cu, 0x028001e0u);  /* DT_0_CFG_0: 640x480 */
			pc_wr(tpg2, 0x80u, 0x2bu);        /* DT_0_CFG_1: RAW10 */
			pc_wr(tpg2, 0x84u, 0x20000be8u);  /* DT_0_CFG_2: payload 8 */
			pc_wr(tpg2, PC_TPG_CTRL, PC_TPG_CTRL_4LANE_1VC); /* 4 lane, 1 VC */
			pc_sleep(2);
			(void)pandora_log_sync();

			for (unsigned i = 0; i < 2; i++) {
				vm_offset_t c = ml_io_map_unmappable(inst[i].pa, 0x5e80u,
				    VM_WIMG_IO);
				unsigned rst = 0, try = 0;
				uint32_t rdi_base = 0;

				if (!c) {
					printf("PANDORA SLICEB: %s map failed\n",
					    inst[i].name);
					continue;
				}
				if (i == 0) {
					/* positive control: fresh reset on CSID0 */
					rst = pc_csid_reset_once(c);
				} else {
					/* CSID2 already reset+armed at 4.3 s; do not repeat */
					rst = 1;
				}
				printf("PANDORA SLICEB: %s rst=%u\n", inst[i].name, rst);
				pc_wr(c, 0x880u, 0x38032103u);  /* RX_CFG0: tpg2 mux */
				pc_wr(c, 0x884u, 0x1u);         /* RX_CFG1: ECC */
				for (try = 0; try < 50; try++) {
					pc_wr(c, PC_RDI_CFG0(0), 0x002bf160u);
					if (pc_rd(c, PC_RDI_CFG0(0)) == 0x002bf160u) {
						rdi_base = PC_RDI_CFG0(0);
						break;
					}
					pc_sleep(1);
				}
				if (!rdi_base) {
					printf("PANDORA SLICEB: %s RDI0 latch failed\n",
					    inst[i].name);
					continue;
				}
				pc_wr(c, PC_RDI_CFG0(0), 0x002bf160u);
				pc_wr(c, PC_RDI_CFG1(0), 0x8000u);
				pc_wr(c, 0x5498u, 0x9u);        /* PIX_STORE */
				pc_wr(c, PC_RDI_CTRL(0), 0x0u); /* START_CMD: stop */
				pc_wr(c, PC_RDI_CFG0(0),
				    pc_rd(c, PC_RDI_CFG0(0)) | 0x80000000u);
				for (unsigned k = 0; k < 2; k++) {
					pc_wr(c, 0x118u, 0x100u);   /* AUP_CMD: RDI0 */
					pc_wr(c, 0x11cu, 0x1u);     /* RUP_AUP_CMD */
				}
				pc_wr(c, 0x114u, 0x100u);       /* RUP_CMD: RDI0 */
				pc_wr(c, 0x11cu, 0x1u);
				pc_wr(c, PC_RDI_CTRL(0), PC_RDI_CTRL_START); /* START_CMD: 1 */
				pc_sleep(2);
				pc_rx_cfg0_report(c, "v19-bisect");
				pc_rdi_irq_report(c, "v19-bisect");
				pc_sleep(2);
				/* v21: the missing piece v18-v20 had - the TPG only
				 * produces frames after CTRL_CMD TEST_EN (P5b of the
				 * proven stream: "start TPG after RX/RDI ready"). Fire it
				 * once when the first instance's RX/RDI is ready; the
				 * second instance's RX muxes to the same running TPG. */
				if (i == 0) {
					pc_wr(tpg2, PC_TPG_CTRL_CMD, PC_TPG_CMD_TEST_EN);
					pc_sleep(2);
					printf("PANDORA SLICEB: tpg2 TEST_EN fired "
					    "ctrl_cmd=%#x hw_status=%#x\n",
					    pc_rd(tpg2, 0x1f4u), pc_rd(tpg2, 0x4u));
					(void)pandora_log_sync();
				}
				uint32_t seen_buf = 0;
				uint32_t seen = pc_sliceb_poll(c, 500, NULL, &seen_buf);
				if (i == 1) {
					/* v45 differential: CSID2 has already proved TPG
					 * EOF. Sweep the three WM block candidates and
					 * use *frame bytes*, not BUF_DONE, as the oracle:
					 * 0x2c00 = mainline WM 0x17; 0x2100/0x2200 =
					 * vendor RDI0 bitmap bits 12/13. */
					/* v87: 0x2100/0x2200 are not camera RDI0 WMs; v45
					 * proved only 0x2c00 ever writes frame bytes. Do
					 * not touch the two non-camera WM blocks while
					 * checking the desktop. */
					static const uint32_t wm_cands[] = { 0x2c00u };

					for (unsigned wi = 0;
					    wi < sizeof(wm_cands) / sizeof(wm_cands[0]);
					    wi++) {
						uint32_t wm = wm_cands[wi];
						unsigned a5n = 0, other = 0;
						uint32_t first = 0;
						unsigned first_idx = 0;

						if (pc_frame_va) {
							volatile uint32_t *fb =
							    (volatile uint32_t *)pc_frame_va;

							for (unsigned k = 0;
							    k < PC_CAM_FRAME_BYTES / 4; k++)
								fb[k] = 0xa5a5a5a5u;
							clean_dcache64(pc_frame_pa,
							    PC_CAM_FRAME_BYTES, TRUE);
						}
						pc_sliceb_vfe2_arm_at(vfe2, wm);
						pc_wr(vfe2, wm + 0x08u, 0x5dcu);
						pc_wr(c, 0x1a8u, 0x10000u);
						pc_wr(c, 0x114u, 0x100u);
						pc_wr(c, 0x118u, 0x100u);
						pc_wr(c, 0x11cu, 0x1u);
						seen_buf = 0;
						seen = pc_sliceb_poll(c, 500, NULL,
						    &seen_buf);
						if (pc_frame_va) {
							volatile uint32_t *fb =
							    (volatile uint32_t *)pc_frame_va;

							pc_dcache_invalidate(pc_frame_va,
							    PC_CAM_FRAME_BYTES);
							for (unsigned k = 0;
							    k < PC_CAM_FRAME_BYTES / 4; k++) {
								uint32_t v = fb[k];

								if (v == 0xa5a5a5a5u)
									a5n++;
								else {
									if (!other) {
										first = v;
										first_idx = k;
									}
									other++;
								}
							}
						}
						printf("PANDORA SLICEB: v45 wmprobe "
						    "off=%#x sof=%u eof=%u buf=%#x "
						    "a5=%u other=%u first=%#x@%u\n",
						    wm, (seen >> 12) & 1,
						    (seen >> 9) & 1, seen_buf,
						    a5n, other, first, first_idx);
						(void)pandora_log_sync();
						pc_wr(vfe2, wm, 0x0u);
					}
				}
				printf("PANDORA SLICEB: %s TPG-mux RESULT rdi=%#x sof=%u "
				    "eof=%u rx_irq=%#x rdin=%#x buf=%#x\n",
				    inst[i].name, seen,
				    (seen & PC_RDIN_INPUT_SOF) ? 1u : 0u,
				    (seen & PC_RDIN_INPUT_EOF) ? 1u : 0u,
				    pc_rd(c, 0x1b0u), pc_rd(c, 0x224u), seen_buf);
				(void)pandora_log_sync();
			}
		}
	}
	pc_sliceb_stream_on(0);

	/* v22 C-PHY BIST: the vendor 2.4.0 bist_3ph array programs a known
	 * pattern into each lane's own receive path (final write 0x0040=0x85
	 * arms it) and the per-lane BIST status/counters at lane+0x144 then
	 * move. This bypasses the sensor entirely: nonzero counters = the
	 * CSIPHY0 lane analog/digital receive path works, pointing the silent
	 * real-sensor window at the sensor output or the electrical link; zero
	 * counters = the lane receive path itself is dead (consistent with the
	 * hw_version=0 anomaly). Runs last: the writes replace the lane receive
	 * config, which is fine because every sensor-window measurement is done. */
	pc_csiphy_mark("cphytest v22 C-PHY BIST on lanes 0/1/2");
	{
		static const struct { uint32_t addr; uint32_t val; } bist[15] = {
			{ 0x0030u, 0x1Cu }, { 0x0034u, 0xFAu }, { 0x0038u, 0xD4u },
			{ 0x003Cu, 0x59u }, { 0x0058u, 0x10u }, { 0x00C8u, 0xAAu },
			{ 0x00D0u, 0xAAu }, { 0x00D4u, 0x64u }, { 0x00D8u, 0x3Eu },
			{ 0x0048u, 0x00u }, { 0x004Cu, 0x07u }, { 0x0050u, 0x00u },
			{ 0x0044u, 0xB1u }, { 0x005Cu, 0x04u }, { 0x0040u, 0x85u },
		};
		static const uint32_t lanes[3] = { 0x0200u, 0x0600u, 0x0A00u };

		for (unsigned i = 0; i < 3; i++) {
			for (unsigned k = 0; k < 15; k++)
				pc_wr(phy0, lanes[i] + bist[k].addr, bist[k].val);
			pc_sleep(5);
			printf("PANDORA SLICEB: bist lane%u armed: st344=%#x st744=%#x "
			    "stB44=%#x trio=%#x/%#x/%#x\n", i, pc_rd(phy0, 0x0344u),
			    pc_rd(phy0, 0x0744u), pc_rd(phy0, 0x0B44u),
			    pc_rd(phy0, 0x0358u), pc_rd(phy0, 0x0758u),
			    pc_rd(phy0, 0x0B58u));
		}
		pc_sleep(50);
		printf("PANDORA SLICEB: bist settle: st344=%#x st744=%#x stB44=%#x "
		    "cnt348=%#x cnt748=%#x cntB48=%#x trio=%#x/%#x/%#x\n",
		    pc_rd(phy0, 0x0344u), pc_rd(phy0, 0x0744u), pc_rd(phy0, 0x0B44u),
		    pc_rd(phy0, 0x0348u), pc_rd(phy0, 0x0748u), pc_rd(phy0, 0x0B48u),
		    pc_rd(phy0, 0x0358u), pc_rd(phy0, 0x0758u), pc_rd(phy0, 0x0B58u));
		(void)pandora_log_sync();
	}

	/* v23 variant scan: the DT says csiphy0/3/4 are "qcom,csiphy-v2.4.0-1"
	 * while csiphy1/2/5 are plain "qcom,csiphy-v2.4.0" - two register-set
	 * variants of the same 2.4.0 hardware. Every anomaly (hw_version=0,
	 * trio=0, BIST=0) was measured on the -1 variant with the plain-v2.4.0
	 * tables. Scan ALL six PHYs with the identical probe (CTRL6=2 hw-version
	 * strobe + lane0 BIST arm) and read back: if the plain-v2.4.0 PHYs
	 * respond and the -1 ones do not, the w84 tables are the wrong variant
	 * for this PHY and the whole receive bring-up must be redone from the
	 * -1 register set. */
	pc_csiphy_mark("cphytest v23 six-PHY variant scan");
	{
		static const struct { uint32_t pa; unsigned variant; } phys[6] = {
			{ 0x09523000u, 1 }, { 0x09525000u, 0 }, { 0x09527000u, 0 },
			{ 0x09529000u, 1 }, { 0x0952B000u, 1 }, { 0x0952D000u, 0 },
		};

		for (unsigned i = 0; i < 6; i++) {
			vm_offset_t b = ml_io_map_unmappable(phys[i].pa, 0x2000u,
			    VM_WIMG_IO);

			if (!b) {
				printf("PANDORA SLICEB: v23 csiphy%u map failed\n", i);
				continue;
			}
			pc_wr(b, PC_CPHY_CTRL(6), 2u);
			pc_sleep(1);
			printf("PANDORA SLICEB: v23 csiphy%u (variant -%d) hwver=%#x "
			    "%#x %#x %#x ctrl4=%#x\n", i, phys[i].variant,
			    pc_rd(b, PC_CPHY_STATUS(12)), pc_rd(b, PC_CPHY_STATUS(13)),
			    pc_rd(b, PC_CPHY_STATUS(14)), pc_rd(b, PC_CPHY_STATUS(15)),
			    pc_rd(b, 0x0210u));
			pc_wr(b, 0x0200u + 0x0040u, 0x85u); /* lane0 BIST arm */
			pc_sleep(5);
			printf("PANDORA SLICEB: v23 csiphy%u bist arm40=%#x st=%#x "
			    "cnt=%#x trio=%#x\n", i, pc_rd(b, 0x0240u),
			    pc_rd(b, 0x0344u), pc_rd(b, 0x0348u), pc_rd(b, 0x0358u));
			(void)pandora_log_sync();
		}
	}
	/* Drop the camera-gated 0.9 V analog vote again. */
	pc_csiphy_mark("cphytest done (sensor left in standby)");
}

/* Stage 20 (pandora_csiphy=20): RPMh + sensor power path only.
 * No CAMCC clock writes, no PHY register writes, no CSID touch. Used to
 * bisect which probe side effect disturbs userland. */
static void
pc_sliceb_poweronly(void)
{
	int ret = 0;

	pc_csiphy_mark("poweronly start: L3I_E0 + sensor power_up + replay");
	if (!pc_bdistm)
		pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	if (!pc_tlmm)
		pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	if (!pc_cci[0])
		pc_cci[0] = ml_io_map_unmappable(PC_CCI_PA(0), 0x1000u, VM_WIMG_IO);
	if (!pc_bdistm || !pc_tlmm || !pc_cci[0]) {
		printf("PANDORA SLICEB: poweronly map failed\n");
		(void)pandora_log_sync();
		return;
	}
	(void)pc_sensor_power_up();
	pc_sleep(20);
	pc_sensor_apply_tbl(pc_wide_tbl, pc_wide_tbl_n, PC_SLICEB_MASTER,
	    PC_SLICEB_SLAVE, 1u, 0u, "wide-poweronly");
	pc_sliceb_stream_on(0);
	pc_sleep(2);
	printf("PANDORA SLICEB: poweronly chip_id=%#x ret=%d\n",
	    pc_sliceb_rd8(0x0000u, &ret), ret);
	(void)pandora_log_sync();
	pc_csiphy_mark("poweronly done");
}

/* Stage 21 (pandora_csiphy=21): read-only PHY liveness, no writes. */
static void
pc_sliceb_phyread(void)
{
	vm_offset_t phy0;

	pc_csiphy_mark("phyread start: csiphy0 read-only");
	phy0 = ml_io_map_unmappable(PC_CSIPHY0_PA, 0x2000u, VM_WIMG_IO);
	if (!phy0) {
		printf("PANDORA SLICEB: phyread map failed\n");
		(void)pandora_log_sync();
		return;
	}
	pc_csiphy0_va = phy0;
	pc_sliceb_cphy_phy_status(phy0, "readonly");
	printf("PANDORA SLICEB: phyread ctrl0=%#x lane_en=%#x ctrl6=%#x ctrl7=%#x "
	    "common1084=%#x common108c=%#x\n", pc_rd(phy0, 0x1000u),
	    pc_rd(phy0, PC_CSIPHY_V240_LANE_EN), pc_rd(phy0, 0x1018u),
	    pc_rd(phy0, 0x101Cu), pc_rd(phy0, 0x1084u), pc_rd(phy0, 0x108Cu));
	(void)pandora_log_sync();
	pc_csiphy_mark("phyread done");
}

/* v100: deferred probe plumbing. Kept at file scope (static storage) exactly like
 * fuxi_adreno.c does, to avoid the fixed thread_call pool's panic-on-exhaustion. */
static thread_call_data_t pc_probe_call;

static void
pc_probe_callout(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p0;
	(void)p1;
	printf("PANDORA SLICEB: cphytest deferred callout running\n");
	(void)pandora_log_sync();
	pc_sliceb_cphytest();
}

static void
pc_sliceb_stream(void)
{
	vm_offset_t csid0;
	uint8_t w_hi = 0, w_lo = 0, h_hi = 0, h_lo = 0;
	int rw0 = -1, rw1 = -1, rh0 = -1, rh1 = -1;
	uint32_t seen_rdi = 0, seen_rx = 0, seen_buf = 0;
	uint32_t base = 0;

	if (pc_csiphy == 4u) {
		pc_sliceb_diag();
		return;
	}
	if (pc_csiphy == 5u) {
		pc_sliceb_wtest();
		return;
	}
	if (pc_csiphy == 6u) {
		pc_sliceb_rtest();
		return;
	}
	if (pc_csiphy == 7u) {
		pc_sliceb_ghtest();
		return;
	}
	if (pc_csiphy == 8u) {
		pc_sliceb_stest();
		return;
	}
	if (pc_csiphy == 9u) {
		pc_sliceb_ttest();
		return;
	}
	if (pc_csiphy == 10u) {
		pc_sliceb_ltest();
		return;
	}
	if (pc_csiphy == 11u) {
		pc_sliceb_utest();
		return;
	}
	if (pc_csiphy == 12u) {
		pc_sliceb_hwreset();
		return;
	}
	if (pc_csiphy == 13u) {
		pc_sliceb_ctest();
		return;
	}
	if (pc_csiphy == 14u) {
		pc_sliceb_p4test();
		return;
	}
	if (pc_csiphy == 15u) {
		pc_sliceb_ptest();
		return;
	}
	if (pc_csiphy == 16u) {
		pc_sliceb_mitest();
		return;
	}
	if (pc_csiphy == 18u || pc_csiphy == 19u) {
		/* v42e: the cphytest branch returns before the later TPG SMMU map,
		 * so lease the camera SMMU bank and allocate the 16 MB frame buffer
		 * here, before pc_sliceb_arm/pc_sliceb_vfe2_arm run. */
		if (!pc_frame_va) {
			int smmu_err = pc_tpg_smmu_map();
			printf("PANDORA SLICEB: v42e pre-cphytest SMMU map "
			    "result=%d frame_va=%#llx\n", smmu_err,
			    (unsigned long long)pc_frame_va);
			(void)pandora_log_sync();
		}
		{
			/* v100: with pandora_csiphy_delay=N, run the probe from a delayed
			 * thread_call instead of inside the boot path. This is the only way
			 * to tell "the probe itself breaks the desktop" apart from
			 * "the desktop never came up" while still validating both. */
			int delay_s = 0;

			(void)PE_parse_boot_argn("pandora_csiphy_delay", &delay_s,
			    sizeof(delay_s));
			if (delay_s > 0) {
				uint64_t deadline;

				thread_call_setup_with_options(&pc_probe_call,
				    pc_probe_callout, NULL,
				    THREAD_CALL_PRIORITY_KERNEL,
				    THREAD_CALL_OPTIONS_ONCE);
				clock_interval_to_deadline(delay_s, NSEC_PER_SEC,
				    &deadline);
				(void)thread_call_enter_delayed(&pc_probe_call,
				    deadline);
				printf("PANDORA SLICEB: cphytest deferred %d s\n",
				    delay_s);
				(void)pandora_log_sync();
			} else {
				pc_sliceb_cphytest();
			}
		}
		return;
	}
	if (pc_csiphy == 20u) {
		pc_sliceb_poweronly();
		return;
	}
	if (pc_csiphy == 21u) {
		pc_sliceb_phyread();
		return;
	}
	if (pc_csiphy >= 17u) {
		pc_sliceb_xtest();
		return;
	}

	pc_csiphy_mark("slice B1 start: map CSID0 + sensor bus (BDISTM/TLMM/CCI0)");
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80u, VM_WIMG_IO);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000u, VM_WIMG_IO);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000u, VM_WIMG_IO);
	for (unsigned n = 0; n < 3; n++)
		pc_cci[n] = ml_io_map_unmappable(PC_CCI_PA(n), 0x1000u, VM_WIMG_IO);
	if (!csid0 || !pc_bdistm || !pc_tlmm || !pc_cci[0]) {
		printf("PANDORA SLICEB: map failed csid0=%#llx bdistm=%#llx tlmm=%#llx "
		    "cci0=%#llx\n", (unsigned long long)csid0,
		    (unsigned long long)pc_bdistm, (unsigned long long)pc_tlmm,
		    (unsigned long long)pc_cci[0]);
		(void)pandora_log_sync();
		return;
	}

	/* Sensor front-end: rails + MCLK 19.2 MHz + CCI0 37.5 MHz, then the
	 * Android-dumped wide table through the verified write path (w44). */
	pc_csiphy_mark("slice B1: sensor power_up (rails/MCLK/CCI)");
	(void)pc_sensor_power_up();
	pc_sleep(20);
	pc_csiphy_mark("slice B1: replay wide init table");
	pc_sensor_apply_tbl(pc_wide_tbl, pc_wide_tbl_n, PC_SLICEB_MASTER,
	    PC_SLICEB_SLAVE, 1u, 0u, "wide-sliceb");

	/* Actual output size: 16-bit big-endian halves, read as single bytes at
	 * 0x034C..0x034F (0x034C x-hi, 0x034D x-lo, ...) by the timed helper. */
	w_hi = pc_sliceb_rd8(0x034cu, &rw0);
	w_lo = pc_sliceb_rd8(0x034du, &rw1);
	h_hi = pc_sliceb_rd8(0x034eu, &rh0);
	h_lo = pc_sliceb_rd8(0x034fu, &rh1);
	printf("PANDORA SLICEB: sensor size 0x034C..0x034F=%#x %#x %#x %#x ret=%d/%d/%d/%d "
	    "-> %ux%u\n", w_hi, w_lo, h_hi, h_lo, rw0, rw1, rh0, rh1,
	    ((unsigned)w_hi << 8) | w_lo, ((unsigned)h_hi << 8) | h_lo);
	(void)pandora_log_sync();

	/* Back to standby before arming CSID: the table may itself end with a
	 * stream-on write, and the source must not run while RDI is configured. */
	pc_sliceb_stream_on(0);
	pc_sleep(2);

	/* CSID mux candidates. PHY_NUM_SEL is csiphy_id (0 for csiphy0), so bit20
	 * must be CLEAR -- the first trial wrote 0x00132103 and armed csiphy1,
	 * which can never see this sensor. lane_assign for the real sensor is not
	 * in the live DT (csiphy0 has no data-lanes child), so =3 sweeps both
	 * documented encodings and keeps the csiphy1 values as controls. */
	if (pc_csiphy >= 3u) {
		static const struct {
			uint32_t cfg;
			const char *tag;
		} cand[] = {
			{ 0x00032103u, "phy0 assign0x3210" },
			{ 0x00001393u, "phy0 assign0x0139" },
			{ 0x00132103u, "phy1 assign0x3210 control" },
			{ 0x00101393u, "phy1 assign0x0139 control" },
		};
		pc_csiphy_mark("slice B1: mux sweep (diag=3, 4 candidates x 500 ms)");
		for (unsigned c = 0; c < (unsigned)(sizeof(cand) / sizeof(cand[0])); c++) {
			pc_sliceb_stream_on(0);
			pc_sleep(2);
			seen_rdi = seen_rx = seen_buf = 0;
			base = pc_sliceb_arm(csid0, cand[c].cfg);
			if (!base) {
				printf("PANDORA SLICEB: cand[%u] %s -> CSID reset timeout\n",
				    c, cand[c].tag);
				(void)pandora_log_sync();
				continue;
			}
			pc_sliceb_stream_on(1);
			seen_rdi = pc_sliceb_poll(csid0, 500, &seen_rx, &seen_buf);
			printf("PANDORA SLICEB: cand[%u] %s rdi=%#x rx=%#x buf=%#x "
			    "sof=%u eof=%u\n", c, cand[c].tag, seen_rdi, seen_rx, seen_buf,
			    (seen_rdi & PC_RDIN_INPUT_SOF) ? 1u : 0u,
			    (seen_rdi & PC_RDIN_INPUT_EOF) ? 1u : 0u);
			(void)pandora_log_sync();
			if (seen_rdi & (PC_RDIN_INPUT_SOF | PC_RDIN_INPUT_EOF))
				break;
		}
	} else {
		/* Single-variable B1 (=2): the fact-corrected mux only. */
		pc_csiphy_mark("slice B1: arm CSID real RX mux 0x00032103");
		base = pc_sliceb_arm(csid0, 0x00032103u);
		if (base) {
			pc_csiphy_mark("slice B1: sensor stream on (source last)");
			pc_sliceb_stream_on(1);
			pc_csiphy_mark("slice B1: polling RDIN IRQ (SOF/EOF/RUP) + RX + BUF_DONE");
			seen_rdi = pc_sliceb_poll(csid0, 800, &seen_rx, &seen_buf);
		} else {
			pc_csiphy_mark("slice B1: CSID reset TIMEOUT - aborting (no RDI)");
		}
	}
	printf("PANDORA SLICEB: RESULT rdi_irq=%#x rx_irq=%#x buf_done=%#x "
	    "sof=%u eof=%u rup=%u frame_done_irq=none\n", seen_rdi, seen_rx,
	    seen_buf, (seen_rdi & PC_RDIN_INPUT_SOF) ? 1u : 0u,
	    (seen_rdi & PC_RDIN_INPUT_EOF) ? 1u : 0u,
	    (seen_rdi & PC_RDIN_RUP_DONE) ? 1u : 0u);
	(void)pandora_log_sync();
	/* PASS is CSID BUF_DONE, not SOF/EOF: SOF/EOF are input-side boundary
	 * events, and 1080 VFE has no frame-done IRQ to wait on. */
	pc_csiphy_mark(seen_buf
	    ? "slice B1 PASS: CSID BUF_DONE (VC0) observed at CSID0 RDI0"
	    : "slice B1 FAIL: no CSID BUF_DONE at CSID0 RDI0");

	pc_csiphy_mark("slice B1: stop (stream off + RDI0 START_CMD=0; no teardown)");
	pc_sliceb_stream_on(0);
	if (base)
		pc_wr(csid0, PC_RDI_CTRL(0), 0x0u);  /* START_CMD: 0 = stop */
	pc_sleep(1);
	pc_sleep(1);
	pc_csiphy_mark("slice B1 done (PHY+sensor parked; VFE DMA/FRAME_INCR is B2)");
}

static void
pc_csiphy0_bringup(void)
{
	pc_sleep(4000);
	pc_csiphy_mark("slice A start: map CAMCC + CSIPHY0");
	pc_camcc = ml_io_map_unmappable(PC_CAMCC_PA, 0x80000, VM_WIMG_IO);
	pc_csiphy0_va = ml_io_map_unmappable(PC_CSIPHY0_PA, PC_CSIPHY0_BYTES, VM_WIMG_IO);
	vm_offset_t phy = pc_csiphy0_va;
	if (!pc_camcc || !phy) {
		printf("PANDORA CSIPHY: map failed camcc=%#llx phy=%#llx\n",
		    (unsigned long long)pc_camcc, (unsigned long long)phy);
		(void)pandora_log_sync();
		return;
	}

	/* Analog rails + MMCX/MX ARC levels before any PHY register access. */
	pc_csiphy_mark("vote analog rails L3I_E0(0p9) L1D_E0(1p2) + MMCX/MX");
	(void)pandora_rpmh_resource("L3I_E0", 0, 900);
	(void)pandora_rpmh_resource("L3I_E0", 4, 1);
	(void)pandora_rpmh_resource("L1D_E0", 0, 1200);
	(void)pandora_rpmh_resource("L1D_E0", 4, 1);
	(void)pandora_rpmh_arc("mmcxc.lvl", 384);
	(void)pandora_rpmh_arc("mx.lvl", 384);
	(void)pandora_log_sync();

	/* Reuse the TPG power/clock tree: GDSCs, PLL0, RCGs, branches. */
	static const uint32_t gdscs[4] = {
		PC_GDSCR, PC_TFE0_GDSCR, PC_TFE1_GDSCR, PC_TFE2_GDSCR };
	static const char *gdsc_names[4] = { "titan_top", "tfe_0", "tfe_1", "tfe_2" };
	for (unsigned i = 0; i < 4; i++) {
		pc_csiphy_mark(gdsc_names[i]);
		(void)pc_tpg_gdsc_up(gdscs[i], gdsc_names[i]);
	}
	pc_csiphy_mark("pll0 enable");
	(void)pc_tpg_pll_enable(0x0000u, 0x0044003eu, 0x8000u, 0x840fu, "pll0");
	for (unsigned i = 0; i < PC_TPG_NRCG; i++) {
		pc_csiphy_mark(pc_tpg_rcgs[i].name);
		(void)pc_tpg_rcg_set(&pc_tpg_rcgs[i]);
	}
	/* phytimer RCG 400 MHz (PLL0_MAIN/3, sel 1 hid 5) + its branch. */
	struct pc_tpg_rcg phytimer = { PC_CSI0PHYTIMER_RCG, 1u, 5u, "csi0phytimer" };
	pc_csiphy_mark("csi0phytimer rcg");
	(void)pc_tpg_rcg_set(&phytimer);

	pc_csiphy_mark("core_ahb + branches");
	pc_wr(pc_camcc, PC_CORE_AHB_CBCR, pc_rd(pc_camcc, PC_CORE_AHB_CBCR) | PC_CBCR_ENABLE);
	pc_sleep(1);
	for (unsigned i = 0; i < PC_TPG_NBRANCH; i++) {
		pc_wr(pc_camcc, pc_tpg_branches[i],
		    pc_rd(pc_camcc, pc_tpg_branches[i]) | PC_CBCR_ENABLE);
		(void)pc_wait_branch_on("csiphy", pc_tpg_branches[i]);
	}
	pc_wr(pc_camcc, PC_CSIPHY0_CLK_CBCR, pc_rd(pc_camcc, PC_CSIPHY0_CLK_CBCR) | PC_CBCR_ENABLE);
	(void)pc_wait_branch_on("csiphy", PC_CSIPHY0_CLK_CBCR);
	pc_wr(pc_camcc, PC_CSI0PHYTIMER_CBCR, pc_rd(pc_camcc, PC_CSI0PHYTIMER_CBCR) | PC_CBCR_ENABLE);
	(void)pc_wait_branch_on("csiphy", PC_CSI0PHYTIMER_CBCR);
	(void)pandora_log_sync();

	/* PHY reset: CTRL0=1, 5-8 ms, =0 (mainline phy_qcom_mipi_csi2_reset). */
	pc_csiphy_mark("PHY reset");
	pc_wr(phy, PC_CPHY_CTRL(0), 1u);
	pc_sleep(8);
	pc_wr(phy, PC_CPHY_CTRL(0), 0u);
	pc_sleep(1);

	/* hw_version_read: CTRL6=2, read STATUS12..15. */
	pc_wr(phy, PC_CPHY_CTRL(6), 2u);
	uint32_t v0 = pc_rd(phy, PC_CPHY_STATUS(12));
	uint32_t v1 = pc_rd(phy, PC_CPHY_STATUS(13));
	uint32_t v2 = pc_rd(phy, PC_CPHY_STATUS(14));
	uint32_t v3 = pc_rd(phy, PC_CPHY_STATUS(15));
	printf("PANDORA CSIPHY: hw_version STATUS12..15 = %#x %#x %#x %#x\n", v0, v1, v2, v3);
	(void)pandora_log_sync();

	/* lanes_enable: CTRL5 lane bitmap (4 data + clk = 0xD5), CTRL6 pwrDN_b=1,
	 * CTRL7=2, CTRL0=0, then the 105-entry lane array (settle substituted,
	 * skew skipped), then mask all IRQs (CTRL11..21=0). */
	unsigned settle = pc_csiphy_settle(PC_WIDE_LINK_FREQ, PC_CPHY_TIMER_RATE);
	printf("PANDORA CSIPHY: link=%llu Hz timer=%u Hz settle_cnt=%u\n",
	    (unsigned long long)PC_WIDE_LINK_FREQ, PC_CPHY_TIMER_RATE, settle);
	pc_csiphy_mark("lanes_enable CTRL5=0xD5");
	pc_wr(phy, PC_CPHY_CTRL(5), 0xD5u);
	pc_wr(phy, PC_CPHY_CTRL(6), 1u);
	pc_wr(phy, PC_CPHY_CTRL(7), 2u);
	pc_wr(phy, PC_CPHY_CTRL(0), 0u);
	for (unsigned i = 0; i < PC_CSIPHY_LANE_REGS_N; i++) {
		const struct pc_csiphy_lane_reg *r = &pc_csiphy_lane_regs_x1e80100[i];
		if (r->type == 2)	/* CSIPHY_SKEW_CAL: skip */
			continue;
		uint32_t val = (r->type == 1) ? (settle & 0xffu) : r->val;
		pc_wr(phy, r->addr, val);
		if (r->delay_us)
			delay(r->delay_us);
	}
	for (unsigned n = 11; n <= 21; n++)
		pc_wr(phy, PC_CPHY_CTRL(n), 0u);
	(void)pandora_log_sync();

	/* Per-lane control readback (not IRQ status): data lane stride 0x400,
	 * 0x00=ctrl0 0x08=settle byte 0x10=ctrl4. Real status is common STATUS0. */
	for (unsigned lane = 0; lane < 4; lane++) {
		uint32_t base = 0x400u * lane;
		printf("PANDORA CSIPHY: LN%u ctrl0=%#x settle_reg=%#x ctrl4=%#x\n",
		    lane, pc_rd(phy, base + 0x00), pc_rd(phy, base + 0x08), pc_rd(phy, base + 0x10));
	}
	printf("PANDORA CSIPHY: common CTRL5=%#x CTRL6=%#x CTRL7=%#x STATUS0=%#x\n",
	    pc_rd(phy, PC_CPHY_CTRL(5)), pc_rd(phy, PC_CPHY_CTRL(6)),
	    pc_rd(phy, PC_CPHY_CTRL(7)), pc_rd(phy, PC_CPHY_STATUS(0)));
	pc_csiphy_mark("slice A done (PHY front-end up; CSID real mux is slice B)");
	/* =2 adds slice B1 (real sensor -> CSID RX mux -> RDI0 SOF/EOF). =1 stops
	 * here exactly as the verified w45 baseline did. */
	if (pc_csiphy >= 2u)
		pc_sliceb_stream();
}

static void
pc_tpg_p0_bringup(void)
{
	uint32_t gdscr_before[4];
	uint32_t branch_before[PC_TPG_NBRANCH];
	uint32_t core_before, rcg_cmd_before[PC_TPG_NRCG], rcg_cfg_before[PC_TPG_NRCG];
	uint32_t pll0_mode0, pll0_op0, pll3_mode0, pll3_op0;
	uint32_t gdsc_up_mask = 0;
	bool br_up[PC_TPG_NBRANCH] = {0};
	unsigned gdsc_ok = 0, pll_ok = 0, rcg_ok = 0, br_ok = 0;
	vm_offset_t tpg2, csid0, vfe0;
	uint32_t gcc_hf0 = 0, gcc_sf0 = 0;
	vm_offset_t gccaxi = 0;

	printf("PANDORA TPG: P0 bring-up starts (CAMSS TPG clock/power tree; "
	    "no rail/GPIO/CCI; GCC hf/sf deliberately skipped, direction C)\n");
	/* Let the log file come up and flush the early boot before touching any
	 * camera MMIO, so a freeze leaves the preceding steps on disk. */
	pc_sleep(4000);
	pc_tpg_mark("diag: log ready, about to map CAMCC");

	/* S1: map CAMCC + the three block apertures. Mapping a powered-off
	 * aperture is safe; only the later reads need the clocks up. No unmap. */
	pc_camcc = ml_io_map_unmappable(PC_CAMCC_PA, 0x80000, VM_WIMG_IO);
	pc_tpg_mark("diag: CAMCC mapped");
	tpg2 = ml_io_map_unmappable(PC_TPG2_PA, 0x400, VM_WIMG_IO);
	pc_tpg_mark("diag: tpg2 mapped");
	/* CSID0 aperture is 0x5e80 (isp@900b000 reg): RDI0 CFG0 @0x5480 lies
	 * beyond the first 4K page, so a 0x1000 window faults on RDI writes. */
	csid0 = ml_io_map_unmappable(PC_CSID0_PA, 0x5e80, VM_WIMG_IO);
	pc_tpg_mark("diag: csid0 mapped");
	vfe0 = ml_io_map_unmappable(PC_VFE0_PA, 0x4000, VM_WIMG_IO);
	pc_tpg_mark("diag: vfe0 mapped");
	if (!pc_camcc || !tpg2 || !csid0 || !vfe0) {
		printf("PANDORA TPG: mapping failed camcc=%#llx tpg2=%#llx csid0=%#llx vfe0=%#llx\n",
		    (unsigned long long)pc_camcc, (unsigned long long)tpg2,
		    (unsigned long long)csid0, (unsigned long long)vfe0);
		(void)pandora_log_sync();
		return;
	}

	/* Snapshot power-critical state for reverse-order rollback. */
	static const uint32_t gdscs[4] = {
		PC_GDSCR, PC_TFE0_GDSCR, PC_TFE1_GDSCR, PC_TFE2_GDSCR };
	static const char *gdsc_names[4] = { "titan_top", "tfe_0", "tfe_1", "tfe_2" };
	pc_tpg_mark("diag: about to read CAMCC gdscr snapshot");
	for (unsigned i = 0; i < 4; i++)
		gdscr_before[i] = pc_rd(pc_camcc, gdscs[i]);
	pc_tpg_mark("diag: gdscr snapshot done");
	for (unsigned i = 0; i < PC_TPG_NBRANCH; i++)
		branch_before[i] = pc_rd(pc_camcc, pc_tpg_branches[i]);
	core_before = pc_rd(pc_camcc, PC_CORE_AHB_CBCR);
	for (unsigned i = 0; i < PC_TPG_NRCG; i++) {
		rcg_cmd_before[i] = pc_rd(pc_camcc, pc_tpg_rcgs[i].cmd);
		rcg_cfg_before[i] = pc_rd(pc_camcc, pc_tpg_rcgs[i].cmd + 4);
	}
	pc_tpg_mark("diag: branch/rcg snapshot done");
	pll0_mode0 = pc_rd(pc_camcc, 0x00); pll0_op0 = pc_rd(pc_camcc, 0x04);
	pc_tpg_mark("diag: pll0 snapshot done");
	pll3_mode0 = pc_rd(pc_camcc, 0x3000); pll3_op0 = pc_rd(pc_camcc, 0x3004);
	pc_tpg_mark("diag: pll3 snapshot done");

	/* S2/S3: GDSCs in dependency order (TITAN_TOP is the parent). */
	for (unsigned i = 0; i < 4; i++) {
		pc_tpg_mark(gdsc_names[i]);
		if (pc_tpg_gdsc_up(gdscs[i], gdsc_names[i]) == 0) {
			gdsc_ok++;
			gdsc_up_mask |= (1u << i);
		}
		(void)pandora_log_sync();
	}
	if (gdsc_ok < 4)
		printf("PANDORA TPG: only %u/4 gdsc up; continuing to read what we can\n", gdsc_ok);

	/* S4/S5: PLL0 (csid/cphy_rx/camnoc/AHB) + PLL3 (tfe_0). Enable only;
	 * skip config rewrite when already running. PLL0 1200 MHz, PLL3 720.56. */
	pc_tpg_mark("diag: about to enable pll0");
	if (pc_tpg_pll_enable(0x0000u, 0x0044003eu, 0x8000u, 0x840fu, "pll0") == 0)
		pll_ok++;
	(void)pandora_log_sync();
	pc_tpg_mark("diag: about to enable pll3");
	if (pc_tpg_pll_enable(0x3000u, 0x00480025u, 0x8777u, 0x40fu, "pll3") == 0)
		pll_ok++;
	(void)pandora_log_sync();

	/* S6: RCG rates before enabling the branches (閹?2 discipline). */
	for (unsigned i = 0; i < PC_TPG_NRCG; i++) {
		pc_tpg_mark(pc_tpg_rcgs[i].name);
		if (pc_tpg_rcg_set(&pc_tpg_rcgs[i]) == 0)
			rcg_ok++;
		(void)pandora_log_sync();
	}

	/* S7: CORE_AHB (BRANCH_HALT_DELAY: enable+delay, no halt poll) then the
	 * AHB/AXI/qdss branches. S8: TPG/CSID/VFE + all three cpas_vfe. */
	pc_tpg_mark("diag: about to enable core_ahb");
	pc_wr(pc_camcc, PC_CORE_AHB_CBCR, core_before | PC_CBCR_ENABLE);
	pc_sleep(1);
	(void)pandora_log_sync();
	for (unsigned i = 0; i < PC_TPG_NBRANCH; i++) {
		printf("PANDORA TPG: branch[%u] +%#x\n", i, pc_tpg_branches[i]);
		(void)pandora_log_sync();
		pc_wr(pc_camcc, pc_tpg_branches[i],
		    branch_before[i] | PC_CBCR_ENABLE);
		br_up[i] = (pc_wait_branch_on("tpg", pc_tpg_branches[i]) == 0);
		if (br_up[i])
			br_ok++;
		(void)pandora_log_sync();
	}
	printf("PANDORA TPG: resources gdsc=%u/4 pll=%u/2 rcg=%u/%u branch=%u/%u\n",
	    gdsc_ok, pll_ok, rcg_ok, (unsigned)PC_TPG_NRCG, br_ok, (unsigned)PC_TPG_NBRANCH);
	(void)pandora_log_sync();

	/* S9 (direction B): enable the GCC camera hf/sf AXI bridge now that the
	 * CAMCC domain is fully up. VFE register reads froze without it. Single
	 * sub-page map, never unmapped; read-then-write the two offsets Android
	 * proved readable; BRANCH_HALT_SKIP so no halt poll. */
	pc_tpg_mark("diag: about to map GCC cam-axi page");
	gccaxi = ml_io_map_unmappable(PC_GCC_CAM_AXI_PA, 0x1000, VM_WIMG_IO);
	if (gccaxi) {
		pc_tpg_mark("diag: GCC page mapped, about to read hf/sf");
		gcc_hf0 = pc_rd(gccaxi, PC_GCC_HF_AXI_OFF);
		gcc_sf0 = pc_rd(gccaxi, PC_GCC_SF_AXI_OFF);
		printf("PANDORA TPG: gcc hf=%#x sf=%#x before\n", gcc_hf0, gcc_sf0);
		(void)pandora_log_sync();
		pc_wr(gccaxi, PC_GCC_HF_AXI_OFF, gcc_hf0 | PC_CBCR_ENABLE);
		pc_wr(gccaxi, PC_GCC_SF_AXI_OFF, gcc_sf0 | PC_CBCR_ENABLE);
		printf("PANDORA TPG: gcc hf=%#x sf=%#x after (no halt poll)\n",
		    pc_rd(gccaxi, PC_GCC_HF_AXI_OFF), pc_rd(gccaxi, PC_GCC_SF_AXI_OFF));
		(void)pandora_log_sync();
	} else {
		pc_tpg_mark("gcc cam-axi map FAILED (VFE read may freeze)");
	}

	/* S11: read HW versions only for blocks whose GDSC + clock branches are
	 * confirmed up. A read into a still-powered-off block is a Synchronous
	 * External Abort (the panic this project already hit once), so each read
	 * is gated on its own prerequisites. Print + sync IMMEDIATELY after each
	 * read so an abort on a later block still leaves the earlier versions on
	 * disk. TPG v2.4.0 = 0x20040000. */
	pc_sleep(2);
	uint32_t tv = 0, cv = 0, vv = 0;
	/* branch idx: 0=cpas_ahb 5=csiphy_rx 6=csid 7=vfe0; gdsc bit0=top bit1=tfe_0 */
	if ((gdsc_up_mask & 0x1u) && br_up[0] && br_up[5]) {
		pc_tpg_mark("diag: about to read tpg2 version");
		tv = pc_rd(tpg2, 0x0);
		printf("PANDORA TPG: tpg2@%#x HW_VERSION=%#x (gen=%u rev=%u step=%u) -> %s\n",
		    PC_TPG2_PA, tv, (unsigned)(tv >> 28), (unsigned)((tv >> 16) & 0xfffu),
		    (unsigned)(tv & 0xffffu), (tv == 0x20040000u) ? "TPG_2.4.0" : "UNEXPECTED");
		(void)pandora_log_sync();
	} else {
		pc_tpg_mark("tpg2 version SKIPPED (titan_top/cpas_ahb/csiphy_rx not all up)");
	}
	if ((gdsc_up_mask & 0x1u) && br_up[6] && br_up[5]) {
		pc_tpg_mark("diag: about to read csid0 version");
		cv = pc_rd(csid0, 0x0);
		printf("PANDORA TPG: csid0@%#x HW_VERSION=%#x\n", PC_CSID0_PA, cv);
		(void)pandora_log_sync();
	} else {
		pc_tpg_mark("csid0 version SKIPPED");
	}
	if ((gdsc_up_mask & 0x2u) && br_up[7]) {
		pc_tpg_mark("diag: about to read vfe0 version");
		vv = pc_rd(vfe0, 0x0);
		printf("PANDORA TPG: vfe0@%#x HW_VERSION=%#x\n", PC_VFE0_PA, vv);
		(void)pandora_log_sync();
	} else {
		pc_tpg_mark("vfe0 version SKIPPED");
	}

	/* P1: lease a camera SMMU bank and map the frame buffer to IOVA 0x100000
	 * (SID 0x1c00). Independent of camera power (apps-smmu is always on); the
	 * mapping is kept alive for the VFE DMA in the next increment. */
	pc_tpg_mark("diag: about to map camera SMMU frame buffer");
	int smmu_err = pc_tpg_smmu_map();
	printf("PANDORA TPG: camera SMMU map result=%d\n", smmu_err);
	(void)pandora_log_sync();
	/* Increment 2a: with the camera fully up and the frame buffer mapped,
	 * drive TPG->CSID RDI0 and look for frame events. Gated on the TPG/CSID
	 * HW versions actually read back (a write into a powered-off block is a
	 * Synchronous External Abort). VFE DMA is the next increment (2b). */
	if (tv == 0x20040000u && cv != 0 && cv != 0xffffffffu) {
		pc_tpg_stream_2a(tpg2, csid0, vfe0);
	} else {
		pc_tpg_mark("2a SKIPPED (tpg2/csid0 version not confirmed up)");
	}


	/* Reverse-order power-down: branches off, RCG/PLL state restored, GDSCs
	 * collapsed child-first. Restoring exact before-values leaves no camera
	 * state behind (the w1 rollback discipline). The GCC-enable trial froze the
	 * whole kernel right after the vfe0 version read, i.e. somewhere in here;
	 * every step is marked + synced so a bus hang on any single MMIO write is
	 * pinpointed on disk (the helpers' own prints are not synced). */
	pc_tpg_mark("teardown: begin (reverse order)");
	if (gccaxi) {
		pc_tpg_mark("teardown: about to restore GCC hf/sf");
		pc_wr(gccaxi, PC_GCC_HF_AXI_OFF, gcc_hf0);
		pc_wr(gccaxi, PC_GCC_SF_AXI_OFF, gcc_sf0);
		pc_tpg_mark("teardown: GCC hf/sf restored");
	}
	pc_tpg_mark("teardown: about to restore 12 branches + core_ahb");
	for (unsigned i = 0; i < PC_TPG_NBRANCH; i++)
		pc_wr(pc_camcc, pc_tpg_branches[i], branch_before[i]);
	pc_wr(pc_camcc, PC_CORE_AHB_CBCR, core_before);
	pc_tpg_mark("teardown: branches restored");
	pc_tpg_mark("teardown: about to restore 6 RCGs");
	for (unsigned i = 0; i < PC_TPG_NRCG; i++) {
		pc_wr(pc_camcc, pc_tpg_rcgs[i].cmd + 4, rcg_cfg_before[i]);
		pc_wr(pc_camcc, pc_tpg_rcgs[i].cmd, rcg_cmd_before[i]);
	}
	pc_tpg_mark("teardown: RCGs restored");
	pc_tpg_mark("teardown: about to handle pll0/pll3");
	printf("PANDORA TPG: teardown: pll0 before mode=%#x op=%#x; pll3 before mode=%#x op=%#x\n",
	    pll0_mode0, pll0_op0, pll3_mode0, pll3_op0);
	(void)pandora_log_sync();
	/* Do NOT blind-restore the boot-time off-snapshot to a RUNNING PLL. The
	 * 724f9d2 trial hung the whole bus on exactly these writes (last mark
	 * "about to restore pll0/pll3"; "PLLs restored" never flushed). The verified
	 * CCI path (pc_cci_clk_37mhz) only restores mode/op when the PLL FAILED to
	 * start; on success it leaves PLL0 running. Mirror that: leave PLL0/PLL3
	 * enabled. The RCGs are already back on XO and the GDSCs collapse below, so
	 * the camera is parked; an idle PLL is harmless (the 0460 CCI image booted to
	 * the desktop with PLL0 left running). */
	pc_tpg_mark("teardown: PLLs left running (no blind off-restore; verified CCI behavior)");
	for (unsigned i = 4; i-- > 0;) {
		printf("PANDORA TPG: teardown: about to collapse %s\n", gdsc_names[i]);
		(void)pandora_log_sync();
		pc_tpg_gdsc_down(gdscs[i], gdsc_names[i]);
	}
	pc_tpg_mark("teardown: GDSCs collapsed");
	printf("PANDORA TPG: P0 bring-up done tpg_version=%#x gdsc=%u pll=%u rcg=%u branch=%u\n",
	    tv, gdsc_ok, pll_ok, rcg_ok, br_ok);
	(void)pandora_log_sync();
}

static void
pc_thread(void *arg, wait_result_t result)
{
	(void)arg;
	(void)result;
	unsigned delay_s = 0;
	(void)PE_parse_boot_argn("pandora_camera_delay", &delay_s, sizeof(delay_s));
	(void)PE_parse_boot_argn("pandora_steps", &pc_steps_ms, sizeof(pc_steps_ms));
	if (delay_s) {
		printf("PANDORA CAMERA: waiting %u s before read-only diag\n", delay_s);
		pc_sleep(delay_s * 1000u);
	}
	/* TPG P0 is a self-contained, separately-gated path (pandora_tpg=1). It
	 * does not run the sensor/CCI diagnostics below, so it is a clean single
	 * variable against the verified pandora_camera=1/2 baseline. */
	if (pc_tpg) {
		pc_tpg_p0_bringup();
		goto out;
	}
	/* CSIPHY0 real-sensor receive front-end (pandora_csiphy=1), slice A:
	 * separately gated, clean single variable against the TPG baseline. */
	if (pc_csiphy) {
		pc_csiphy0_bringup();
		goto out;
	}
	/* No GCC map: the GPU/touch drivers already map 0x100000 and report its vote; a second
	 * unmappable mapping of the same aperture plus a later unmap unmaps the shared window. */
	pc_step("CAMCC", PC_CAMCC_PA);
	pc_camcc = ml_io_map_unmappable(PC_CAMCC_PA, 0x80000, VM_WIMG_IO);
	pc_step("BDISTMCLKCC", PC_BDISTM_PA);
	pc_bdistm = ml_io_map_unmappable(PC_BDISTM_PA, 0x6000, VM_WIMG_IO);
	pc_step("TLMM", PC_TLMM_PA);
	pc_tlmm = ml_io_map_unmappable(PC_TLMM_PA, 0xb0000, VM_WIMG_IO);
	if (!pc_camcc || !pc_bdistm || !pc_tlmm) {
		printf("PANDORA CAMERA: mapping failed camcc=%#llx bdistm=%#llx tlmm=%#llx\n",
		    (unsigned long long)pc_camcc,
		    (unsigned long long)pc_bdistm, (unsigned long long)pc_tlmm);
		goto out;
	}
	for (unsigned n = 0; n < 3; n++) {
		pc_step("CCI", PC_CCI_PA(n));
		pc_cci[n] = ml_io_map_unmappable(PC_CCI_PA(n), 0x1000, VM_WIMG_IO);
		if (!pc_cci[n]) {
			printf("PANDORA CAMERA: CCI%u mapping failed\n", n);
			continue;
		}
		pc_cci_dump(n);
	}
	pc_camcc_dump();
	pc_tlmm_dump();
	/* DT strap dump (not MMIO): which sensor would be read first, and what
	 * its rails cost. Values are the live DT's, already cross-checked by
	 * resolving each *-supply phandle to its regulator node. */
	printf("PANDORA CAMERA: sensor0 (wide, ovx10500u 0x20) CCI0 master1 csiphy0 mclk=gpio89 rst=gpio106 "
	    "vana=GPIO107 2.8V vdig=GPIO107 0.95V vaf=GPIO116 3.3V vio=L5M_E1 1.8V bob=B1B_E0 bob2=B2B_E0\n");
	printf("PANDORA CAMERA: sensor3 (tele, s5khpe 0x5a) CCI0 master0 csiphy3 mclk=gpio92 rst=gpio105 "
	    "vana=GPIO113 2.2V vdig=GPIO113 0.95V vio=L5M_E1 vaf=L5N_E1 3.3V custom1=L3N_E1\n");
	printf("PANDORA CAMERA: sensor (ultra, s5kjn5 0x7a) no live-DT node; front (ov50m) not in this run\n");
	printf("PANDORA CAMERA: C-2a diag done (read-only), 3 rear sensors recorded; vendor config not downloaded; "
	    "C-2a issued no rail vote and no write\n");
	/* All read-only evidence (C-2a, C-2b-p, C-2b-w0) is printed before the
	 * first write, so a restart can be attributed to a named w1 step. */
	pc_clock_probe();
	pc_w0_dump();
	pc_w4_pll_snapshot();
	pc_w1_bringup();
	printf("PANDORA CAMERA: C-2b-w1 thread done\n");
	/* Stage D: real driver bring-up (power + driver read/write path), distinct
	 * from the read-only diagnostics above. Leaves sensors powered for use. */
	pc_sensor_init();
out:
	/* Deliberately no unmaps anywhere in this file: a one-shot boot diagnostic shares
	 * the TLMM/CCI apertures with the worker threads (and the GCC aperture already taught
	 * the lesson), so the maps stay for the whole boot, like the other pandora drivers. */
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

void
pandora_camera_init(void)
{
	(void)PE_parse_boot_argn("pandora_camera", &pc_level, sizeof(pc_level));
	(void)PE_parse_boot_argn("pandora_tpg", &pc_tpg, sizeof(pc_tpg));
	(void)PE_parse_boot_argn("pandora_csiphy", &pc_csiphy, sizeof(pc_csiphy));
	if (!pc_level && !pc_tpg && !pc_csiphy) {
		return;
	}
	if (pc_started) {
		return;
	}
	pc_started = true;
	thread_t thread;
	if (kernel_thread_start(pc_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("PANDORA CAMERA: diag thread allocation failed\n");
	}
}
#endif /* PANDORA */
