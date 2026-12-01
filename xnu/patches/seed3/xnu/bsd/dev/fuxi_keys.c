/*
 * FUXI keys: polled Power / Volume up / Volume down for SweetHIDButtons.
 * Hardware (live DT research/device/probe-09/live.dtb, docs-lanes/buttons.md):
 *   Power    PMK8550 SID 0, pon_hlos@1300 RT_STS 0x1310 bit 7 (KPDPWR_N_SET)
 *   Vol down PMK8550 SID 0, same register, bit 6 (RESIN_N_SET)
 *   Vol up   PM8550 SID 1, GPIO6 @0x8d00, RT_STS 0x8d10 bit 0, active low
 *            (gpio_keys/vol_up: gpios <pm8550_gpios 6 GPIO_ACTIVE_LOW>,
 *            key_vol_up_default: input, pull-up, power-source 1)
 * SPMI PMIC arbiter v7 (qcom,spmi@c42d000, EE 0): core 0x0c400000 (APID map
 * 0x2000 + 4n), cnfg 0x0c42d000 (owner 4n), obsrvr 0x0c440000 (0x20 per
 * APID), chnls 0x0c500000 (0x1000 per APID). Offsets as Linux
 * drivers/spmi/spmi-pmic-arb.c v7.
 * READ ONLY by default: the only stores issue EXT_READL on observer
 * channels. With boot-arg fuxikeys_gpiocfg=1, and only if GPIO6 is not an
 * enabled input, the Linux pinctrl defaults for that one pin are written
 * through its RW channel (volatile PMIC GPIO config, nothing else).
 */
#if defined(FUXI)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#if defined(PANDORA)
#include <vm/pmap.h>
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, uint32_t);
#endif

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern kern_return_t thread_terminate(thread_t);
extern void sweet_hid_key(int key, int down);
#if defined(PANDORA)
extern void pandora_shot_request(void);         /* bsd/dev/pandora_files.c (0308) */
#endif
extern void fuxi_perf_input(void);
void fuxi_keys_init(void);

#define FK_CORE_PA     0x0c400000u
#define FK_CNFG_PA     0x0c42d000u
#define FK_OBS_PA      0x0c440000u   /* EE 0 */
#define FK_CHNLS_PA    0x0c500000u
#define FK_MAP_OFF     0x2000u
#define FK_MAX_APIDS   1024u
#define FK_PON_PPID    0x013u        /* SID 0, 0x13xx */
#define FK_GPIO_PPID   0x18du        /* SID 1, 0x8dxx = GPIO6 */
#define FK_PON_RT      0x10u
#define FK_PON_PWR     0x80u
#define FK_PON_RESIN   0x40u
#define FK_NO_APID     0xffffu

static vm_offset_t fk_core, fk_cnfg, fk_obs;
static uint16_t fk_pon_apid = FK_NO_APID, fk_gpio_apid = FK_NO_APID;
static uint32_t fk_last_status;
static bool fk_started;
static int fk_chan;

static uint32_t
fk_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

/* v7 can map one PPID more than once; prefer the entry owned by EE 0. */
static uint16_t
fk_find_apid(uint16_t ppid, uint32_t count, unsigned *owner_out)
{
	uint16_t found = FK_NO_APID;
	unsigned found_owner = 7;
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t map = fk_rd(fk_core, FK_MAP_OFF + 4u * i);
		if (map == 0 || ((map >> 8) & 0xfffu) != ppid) {
			continue;
		}
		unsigned owner = fk_rd(fk_cnfg, 4u * i) & 7u;
		if (found == FK_NO_APID || owner == 0) {
			found = (uint16_t)i;
			found_owner = owner;
		}
	}
	*owner_out = found_owner;
	return found;
}

static bool
fk_read(uint16_t apid, uint8_t reg, uint8_t *out)
{
	if (apid == FK_NO_APID) {
		return false;
	}
	uint32_t off = 0x20u * apid;
	uint32_t cmd = (1u << 27) | ((uint32_t)reg << 4); /* EXT_READL, 1 byte */
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(fk_obs + off) = cmd;
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 1000; ++i) {
		fk_last_status = fk_rd(fk_obs, off + 0x08u);
		if (fk_last_status & 1u) {
			if (fk_last_status & 0x0eu) {
				return false;
			}
			*out = (uint8_t)fk_rd(fk_obs, off + 0x18u);
			return true;
		}
		delay(1);
	}
	return false;
}

/* Opt-in only (fuxikeys_gpiocfg=1): one EXT_WRITEL on the pin's RW channel. */
static bool
fk_write(vm_offset_t chan, uint8_t reg, uint8_t val)
{
	*(volatile uint32_t *)(chan + 0x10u) = val;           /* WDATA0 */
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(chan + 0x00u) = (uint32_t)reg << 4; /* EXT_WRITEL */
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 1000; ++i) {
		fk_last_status = fk_rd(chan, 0x08u);
		if (fk_last_status & 1u) {
			return (fk_last_status & 0x0eu) == 0;
		}
		delay(1);
	}
	return false;
}

static bool
fk_gpio_input(uint8_t subtype, uint8_t mode, uint8_t en)
{
	unsigned dir = subtype >= 0x10u && subtype <= 0x13u ?
	    mode & 3u : (mode >> 4) & 7u;
	return (en & 0x80u) && (dir == 0 || dir == 2);
}

static bool
fk_gpio_dump(const char *when, uint8_t *subtype, uint8_t *mode, uint8_t *en)
{
	uint8_t type = 0, vin = 0, pull = 0, rt = 0;
	bool ok = fk_read(fk_gpio_apid, 0x04, &type) &&
	    fk_read(fk_gpio_apid, 0x05, subtype) &&
	    fk_read(fk_gpio_apid, 0x40, mode) &&
	    fk_read(fk_gpio_apid, 0x41, &vin) &&
	    fk_read(fk_gpio_apid, 0x42, &pull) &&
	    fk_read(fk_gpio_apid, 0x46, en) &&
	    fk_read(fk_gpio_apid, 0x10, &rt);
	printf("FUXI KEYS: %s gpio6 ok=%d type=%#x subtype=%#x mode=%#x vin=%#x pull=%#x en=%#x rt=%#x\n",
	    when, ok, type, *subtype, *mode, vin, pull, *en, rt);
	return ok;
}

static void
fk_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&fk_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static bool __unused
fk_setup(void)
{
	fk_core = ml_io_map(FK_CORE_PA, 0x3000);
	fk_cnfg = ml_io_map(FK_CNFG_PA, 0x1000);
	fk_obs = ml_io_map(FK_OBS_PA, 0x8000);
	if (!fk_core || !fk_cnfg || !fk_obs) {
		printf("FUXI KEYS: MMIO mapping failed\n");
		return false;
	}
	uint32_t version = fk_rd(fk_core, 0);
	uint32_t count = fk_rd(fk_core, 4) & 0x7ffu;
	if (version < 0x70000000u || version >= 0x80000000u ||
	    count == 0 || count > FK_MAX_APIDS) {
		printf("FUXI KEYS: unsupported arbiter version=%#x apids=%u\n",
		    version, count);
		return false;
	}
	unsigned pon_owner, gpio_owner;
	fk_pon_apid = fk_find_apid(FK_PON_PPID, count, &pon_owner);
	fk_gpio_apid = fk_find_apid(FK_GPIO_PPID, count, &gpio_owner);
	uint8_t ptype = 0, psub = 0, pon = 0;
	bool pok = fk_read(fk_pon_apid, 0x04, &ptype) &&
	    fk_read(fk_pon_apid, 0x05, &psub) &&
	    fk_read(fk_pon_apid, FK_PON_RT, &pon);
	printf("FUXI KEYS: arb=%#x apids=%u pon-apid=%u/ee%u gpio6-apid=%u/ee%u pon ok=%d type=%#x subtype=%#x rt=%#x st=%#x\n",
	    version, count, fk_pon_apid, pon_owner, fk_gpio_apid, gpio_owner,
	    pok, ptype, psub, pon, fk_last_status);
	if (!pok) {
		fk_pon_apid = FK_NO_APID;
	}

	uint8_t subtype = 0, mode = 0, en = 0;
	bool gok = fk_gpio_dump("boot", &subtype, &mode, &en);
	if (gok && !fk_gpio_input(subtype, mode, en)) {
		int cfg = 0;
		(void)PE_parse_boot_argn("fuxikeys_gpiocfg", &cfg, sizeof(cfg));
		vm_offset_t chan = 0;
		if (cfg == 1 && gpio_owner == 0) {
			chan = ml_io_map(FK_CHNLS_PA + 0x1000u * fk_gpio_apid, 0x1000);
		}
		if (chan) {
			/* Linux pinctrl-spmi-gpio order for key_vol_up_default. */
			bool wok = fk_write(chan, 0x41, 0x01) &&  /* VIN1 (power-source 1) */
			    fk_write(chan, 0x42, 0x00) &&          /* pull-up 30 uA */
			    fk_write(chan, 0x40, 0x00) &&          /* digital input */
			    fk_write(chan, 0x46, 0x80);            /* enable */
			printf("FUXI KEYS: gpio6 configured as input: ok=%d st=%#x\n",
			    wok, fk_last_status);
			gok = fk_gpio_dump("after-cfg", &subtype, &mode, &en);
		} else {
			printf("FUXI KEYS: gpio6 cfg skipped (fuxikeys_gpiocfg=%d owner=ee%u)\n",
			    cfg, gpio_owner);
		}
	}
	if (!gok || !fk_gpio_input(subtype, mode, en)) {
		printf("FUXI KEYS: gpio6 not an enabled input; volume-up withheld\n");
		fk_gpio_apid = FK_NO_APID;
	}
	if (fk_pon_apid == FK_NO_APID && fk_gpio_apid == FK_NO_APID) {
		printf("FUXI KEYS: no readable keys\n");
		return false;
	}
	printf("FUXI KEYS: polling every 20 ms (power=%d volume-up=%d volume-down=%d)\n",
	    fk_pon_apid != FK_NO_APID, fk_gpio_apid != FK_NO_APID,
	    fk_pon_apid != FK_NO_APID);
	return true;
}

#if defined(PANDORA)
/*
 * 17 Pro (SM8850): SPMI PMIC arbiter v8 ("qcom,canoe-spmi-pmic-arb", Linux
 * drivers/spmi/spmi-pmic-arb.c v8): core 0x0c400000 (FEATURES +4: bus 0 APID count, 13
 * bits), APID->PPID map at "chnl_map" 0x0c403000 + 4n (PPID bits 0-12), bus 0 owner table
 * "chnl_owner" 0x0c42a000 + 4n (owner bits 0-2), observer channels 0x0c4c0000 +
 * 0x40000 * ee + 0x20 * apid (same CMD/STATUS/RDATA0 as v7). PMK8850 (SID 0) pon_hlos@1300:
 * RT_STS 0x1310 bit 7 power, bit 6 resin = volume down, as on the Xiaomi 13.
 * Volume up is gpio-keys on TLMM GPIO 101 (active low), 0x1000 per pin from 0x0f100000:
 * the DT says 0x0f000000 but the downstream pinctrl-canoe.ko adds 0x100000 (its pin table
 * holds 0x100000 + 0x1000 * n) and a read at 0x0f065000 hangs the bus.
 * GPIO_IN_OUT at +4 bit 0 (pinctrl-kaanapali.c). Read only: the only stores are observer
 * EXT_READL commands.
 */
#define PK_CORE_PA     0x0c400000u
#define PK_MAP_PA      0x0c403000u
#define PK_OWN_PA      0x0c42a000u
#define PK_OBS_PA      0x0c4c0000u   /* EE 0 */
#define PK_TLMM_GPIO   0x0f165000u   /* 0x0f100000 + 0x1000 * 101 */
#define PK_MAX_APIDS   8192u

static vm_offset_t pk_map, pk_own, pk_tlmm;
static uint32_t pk_polls;
static uint32_t pk_mask = 3;  /* boot-arg pandora_keys: bit 0 PMIC (power, volume down), bit 1 GPIO 101 */

/* Boot-arg pandora_steps=MS: before the first access to each register region say which,
 * then wait MS, so a bus hang leaves its name in the log file. */
static unsigned pk_steps_ms;

static void
pk_step(const char *what, uint32_t pa)
{
	if (pk_steps_ms) {
		printf("PANDORA KEYS: next: first read of %s at %#x\n", what, pa);
		fk_sleep(pk_steps_ms);
	}
}

static uint16_t
pk_find_apid(uint16_t ppid, uint32_t count, unsigned *owner_out)
{
	uint16_t found = FK_NO_APID;
	unsigned found_owner = 7;
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t map = fk_rd(pk_map, 4u * i);
		if (map == 0 || (map & 0x1fffu) != ppid) {
			continue;
		}
		unsigned owner = fk_rd(pk_own, 4u * i) & 7u;
		if (found == FK_NO_APID || owner == 0) {
			found = (uint16_t)i;
			found_owner = owner;
		}
	}
	*owner_out = found_owner;
	return found;
}

/* Volume up pressed (GPIO 101 low). */
static bool
pk_volup(bool *pressed)
{
	*pressed = (fk_rd(pk_tlmm, 0x4) & 1u) == 0;
	return true;
}

static bool
pk_setup(void)
{
	fk_core = ml_io_map(PK_CORE_PA, 0x1000);
	pk_map = ml_io_map(PK_MAP_PA, 0x8000);
	pk_own = ml_io_map(PK_OWN_PA, 0x8000);
	fk_obs = ml_io_map(PK_OBS_PA, 0x40000);
	pk_tlmm = ml_io_map(PK_TLMM_GPIO, 0x1000);
	if (!fk_core || !pk_map || !pk_own || !fk_obs || !pk_tlmm) {
		printf("PANDORA KEYS: MMIO mapping failed\n");
		return false;
	}
	(void)PE_parse_boot_argn("pandora_keys", &pk_mask, sizeof(pk_mask));
	(void)PE_parse_boot_argn("pandora_steps", &pk_steps_ms, sizeof(pk_steps_ms));
	printf("PANDORA KEYS: pandora_keys=%u\n", pk_mask);
	if (!(pk_mask & 1u)) {
		goto gpio;
	}
	pk_step("arbiter core (version)", PK_CORE_PA);
	uint32_t version = fk_rd(fk_core, 0);
	uint32_t count = fk_rd(fk_core, 4) & 0x1fffu;
	printf("PANDORA KEYS: arbiter version=%#x bus0 apids=%u\n", version, count);
	if (version < 0x80000000u || count == 0 || count > PK_MAX_APIDS) {
		printf("PANDORA KEYS: not an arbiter v8, keys off\n");
		return false;
	}
	unsigned owner;
	pk_step("APID map", PK_MAP_PA);
	(void)fk_rd(pk_map, 0);
	pk_step("bus 0 owner table", PK_OWN_PA);
	(void)fk_rd(pk_own, 0);
	fk_pon_apid = pk_find_apid(FK_PON_PPID, count, &owner);
	printf("PANDORA KEYS: PON PPID 0x013 -> APID %u (owner ee%u)\n", fk_pon_apid, owner);
	pk_step("observer channel of that APID", PK_OBS_PA + 0x20u * fk_pon_apid);
	uint8_t ptype = 0, psub = 0, pon = 0;
	bool pok = fk_read(fk_pon_apid, 0x04, &ptype) &&
	    fk_read(fk_pon_apid, 0x05, &psub) &&
	    fk_read(fk_pon_apid, FK_PON_RT, &pon);
	printf("PANDORA KEYS: pon-apid=%u/ee%u ok=%d type=%#x subtype=%#x rt=%#x st=%#x\n",
	    fk_pon_apid, owner, pok, ptype, psub, pon, fk_last_status);
	if (!pok) {
		fk_pon_apid = FK_NO_APID;
	}
gpio:
	if (!(pk_mask & 2u)) {
		pk_tlmm = 0;
		goto done;
	}
	pk_step("TLMM GPIO 101", PK_TLMM_GPIO);
	uint32_t ctl = fk_rd(pk_tlmm, 0x0), io = fk_rd(pk_tlmm, 0x4);
	printf("PANDORA KEYS: gpio101 ctl=%#x io=%#x\n", ctl, io);
	/* GPIO 101 must be a GPIO input: FUNC (bits 2-5) 0, OE (bit 9) off. PULL (bits 0-1)
	 * is only logged: the board may pull the key line up itself. */
	if ((ctl & 0x3cu) != 0 || (ctl & 0x200u)) {
		printf("PANDORA KEYS: gpio101 not a GPIO input; volume-up withheld\n");
		pk_tlmm = 0;
	}
done:
	if (fk_pon_apid == FK_NO_APID && !pk_tlmm) {
		return false;
	}
	printf("PANDORA KEYS: polling every 20 ms (power=%d volume-up=%d volume-down=%d)\n",
	    fk_pon_apid != FK_NO_APID, pk_tlmm != 0, fk_pon_apid != FK_NO_APID);
	return true;
}

/*
 * 0214: the PMK8850 RTC (SID 0, rtc@6100, PPID 0x061) in seconds as the hardware counts them, read as
 * Linux rtc-pm8xxx reads a pmk8350-rtc: control 0x6146 bit 7 set when the RTC runs, data 0x6148-0x614b
 * little endian; when byte 0 has changed by the time the four were read, read them again. Asked for at
 * IOKitInitializeTime, before the keys start, so it maps the arbiter itself. Read only.
 */
int pandora_rtc_read(uint32_t *secs);
int
pandora_rtc_read(uint32_t *secs)
{
	static uint16_t apid = FK_NO_APID;
	fk_core = fk_core ? fk_core : ml_io_map(PK_CORE_PA, 0x1000);
	pk_map = pk_map ? pk_map : ml_io_map(PK_MAP_PA, 0x8000);
	pk_own = pk_own ? pk_own : ml_io_map(PK_OWN_PA, 0x8000);
	fk_obs = fk_obs ? fk_obs : ml_io_map(PK_OBS_PA, 0x40000);
	if (!fk_core || !pk_map || !pk_own || !fk_obs) {
		return -1;
	}
	if (apid == FK_NO_APID) {
		const uint32_t count = fk_rd(fk_core, 4) & 0x1fffu;
		unsigned owner;
		if (fk_rd(fk_core, 0) < 0x80000000u || count == 0 || count > PK_MAX_APIDS) {
			return -2;
		}
		apid = pk_find_apid(0x061, count, &owner);
		if (apid == FK_NO_APID) {
			return -3;
		}
	}
	uint8_t ctrl = 0, b[4], b0;
	if (!fk_read(apid, 0x46, &ctrl)) {
		return -4;
	}
	if (!(ctrl & 0x80u)) {
		return -5;
	}
	for (int tries = 0; tries < 2; tries++) {
		for (int i = 0; i < 4; i++) {
			if (!fk_read(apid, (uint8_t)(0x48 + i), &b[i])) {
				return -4;
			}
		}
		if (!fk_read(apid, 0x48, &b0)) {
			return -4;
		}
		if (b0 == b[0]) {
			break;
		}
	}
	*secs = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
	return 0;
}

/*
 * 0247: N (1-8) bytes from register REG of peripheral PPID (SID << 8 | peripheral) in one observer
 * EXT_READL, for bsd/dev/pandora_therm.c: byte count - 1 in bits 0-2, the data in RDATA0 and RDATA1, as
 * Linux spmi-pmic-arb pmic_arb_read_cmd. The arbiter is mapped as pandora_rtc_read does; the APIDs of
 * up to four PPIDs are kept. Read only. 0, or the negative step that failed.
 */
static struct {
	uint16_t ppid, apid;
	uint8_t owner;
} ps_seen[16];
static unsigned ps_nseen;

#define PS_OWN1_PA 0x0c43b000u   /* bus 1's "chnl_owner" (spmi@c437000) */
static vm_offset_t ps_own1;

/* The arbiter mapped, and the APID of PPID with its write owner (EE); sixteen are kept. 0, or the
 * negative step that failed. PPID is the SID byte << 8 | peripheral, the SID byte with the bus in bits
 * 5-6 as the ADC writes it (pmih010x 0x27: bus 1, SID 7). Arbiter v8 numbers bus 1's APIDs after bus
 * 0's (FEATURES +4 and +8: each bus's count), keeps one APID->PPID map for both and an owner table per
 * bus, indexed from the bus's first APID (Linux _pmic_arb_init_apid_v7, pmic_arb_apid_owner_v8). */
static int
ps_apid(uint16_t ppid, uint16_t *apid_out, unsigned *owner_out)
{
	fk_core = fk_core ? fk_core : ml_io_map(PK_CORE_PA, 0x1000);
	pk_map = pk_map ? pk_map : ml_io_map(PK_MAP_PA, 0x8000);
	pk_own = pk_own ? pk_own : ml_io_map(PK_OWN_PA, 0x8000);
	fk_obs = fk_obs ? fk_obs : ml_io_map(PK_OBS_PA, 0x40000);
	if (!fk_core || !pk_map || !pk_own || !fk_obs) {
		return -2;
	}
	for (unsigned i = 0; i < ps_nseen; i++) {
		if (ps_seen[i].ppid == ppid) {
			*apid_out = ps_seen[i].apid;
			*owner_out = ps_seen[i].owner;
			return 0;
		}
	}
	const unsigned bus = ppid >> 13;
	if (bus > 1) {
		return -3;
	}
	uint32_t base = 0, count = 0;
	for (unsigned b = 0; b <= bus; b++) {
		base += count;
		count = fk_rd(fk_core, 4 + 4 * b) & 0x1fffu;
	}
	if (fk_rd(fk_core, 0) < 0x80000000u || count == 0 || base + count > PK_MAX_APIDS) {
		return -3;
	}
	if (bus && !ps_own1) {
		ps_own1 = ml_io_map_unmappable(PS_OWN1_PA, 0x8000, VM_WIMG_IO);
	}
	const vm_offset_t own = bus ? ps_own1 : pk_own;
	if (!own) {
		return -2;
	}
	uint16_t apid = FK_NO_APID;
	unsigned owner = 7;
	for (uint32_t i = base; i < base + count; ++i) {
		const uint32_t map = fk_rd(pk_map, 4u * i);
		if (map == 0 || (map & 0x1fffu) != (ppid & 0x1fffu)) {
			continue;
		}
		const unsigned o = fk_rd(own, 4u * (i - base)) & 7u;
		if (apid == FK_NO_APID || o == 0) {
			apid = (uint16_t)i;
			owner = o;
		}
	}
	if (apid == FK_NO_APID) {
		return -3;
	}
	printf("PANDORA SPMI: PPID %#x (bus %u) -> APID %u (owner ee%u)\n", ppid & 0x1fffu, bus, apid, owner);
	if (ps_nseen < 16) {
		ps_seen[ps_nseen].ppid = ppid;
		ps_seen[ps_nseen].apid = apid;
		ps_seen[ps_nseen].owner = (uint8_t)owner;
		ps_nseen++;
	}
	*apid_out = apid;
	*owner_out = owner;
	return 0;
}

int pandora_spmi_read(uint16_t ppid, uint8_t reg, uint8_t *buf, unsigned n);
int
pandora_spmi_read(uint16_t ppid, uint8_t reg, uint8_t *buf, unsigned n)
{
	if (n == 0 || n > 8) {
		return -1;
	}
	uint16_t apid;
	unsigned owner;
	const int e = ps_apid(ppid, &apid, &owner);
	if (e) {
		return e;
	}
	const uint32_t off = 0x20u * apid;
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(fk_obs + off) = (1u << 27) | ((uint32_t)reg << 4) | (n - 1u);
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 1000; ++i) {
		const uint32_t st = fk_rd(fk_obs, off + 0x08u);
		if (st & 1u) {
			if (st & 0x0eu) {
				return -4;
			}
			const uint32_t d[2] = {fk_rd(fk_obs, off + 0x18u), n > 4 ? fk_rd(fk_obs, off + 0x1cu) : 0u};
			for (unsigned k = 0; k < n; k++) {
				buf[k] = (uint8_t)(d[k / 4] >> (8 * (k % 4)));
			}
			return 0;
		}
		delay(1);
	}
	return -5;
}

/*
 * 0252: N (1-8) bytes to register REG of peripheral PPID in one EXT_WRITEL (opcode 0) on PPID's read-write
 * channel, as Linux spmi-pmic-arb pmic_arb_write_cmd on v8: "chnls" 0x0c900000 + 0x200 * APID, the data in
 * WDATA0 (+0x10) and WDATA1 (+0x14), then the command at +0, byte count - 1 in bits 0-2; STATUS (+0x08)
 * bit 0 done, bits 1-6 failed, CRC, parity, NACK, denied, dropped (pmic_arb_check_chnl_status_v8p5).
 * Only for a PPID whose write owner is EE 0 (ours), as Linux checks. For pandora_therm.c's thermal-monitor
 * setup. 0, or the negative step that failed (-6 not ours to write).
 */
#define PS_CHNLS_PA 0x0c900000u

int pandora_spmi_write(uint16_t ppid, uint8_t reg, const uint8_t *buf, unsigned n);
int
pandora_spmi_write(uint16_t ppid, uint8_t reg, const uint8_t *buf, unsigned n)
{
	static struct {
		uint32_t pa;
		vm_offset_t va;
	} page[16];
	if (n == 0 || n > 8) {
		return -1;
	}
	uint16_t apid;
	unsigned owner;
	const int e = ps_apid(ppid, &apid, &owner);
	if (e) {
		return e;
	}
	if (owner != 0) {
		return -6;
	}
	const uint32_t pa = PS_CHNLS_PA + 0x200u * apid;
	vm_offset_t va = 0;
	for (unsigned i = 0; i < 16 && !va; i++) {
		if (!page[i].va) {
			page[i].va = ml_io_map_unmappable(pa & ~0xfffu, 0x1000, VM_WIMG_IO);
			page[i].pa = pa & ~0xfffu;
		}
		if (page[i].va && page[i].pa == (pa & ~0xfffu)) {
			va = page[i].va;
		}
	}
	if (!va) {
		return -2;
	}
	const vm_offset_t ch = va + (pa & 0xfffu);
	uint32_t d[2] = {0, 0};
	for (unsigned k = 0; k < n; k++) {
		d[k / 4] |= (uint32_t)buf[k] << (8 * (k % 4));
	}
	*(volatile uint32_t *)(ch + 0x10u) = d[0];
	if (n > 4) {
		*(volatile uint32_t *)(ch + 0x14u) = d[1];
	}
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(ch + 0x00u) = ((uint32_t)reg << 4) | (n - 1u);
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 1000; ++i) {
		const uint32_t st = fk_rd(ch, 0x08u);
		if (st & 1u) {
			return (st & 0x7eu) ? -4 : 0;
		}
		delay(1);
	}
	return -5;
}
#endif /* PANDORA */

static void
fk_thread(void *arg, wait_result_t result)
{
	static const char *names[3] = {"power", "volume-up", "volume-down"};
	int state[3] = {0, 0, 0}, last[3] = {0, 0, 0}, hold[3] = {0, 0, 0};
	unsigned errors = 0;
#if defined(PANDORA)
	bool shot_chord = false;
#endif
	(void)arg;
	(void)result;
#if defined(PANDORA)
	if (!pk_setup()) {
		goto out;
	}
#else
	if (!fk_setup()) {
		goto out;
	}
#endif
	for (;;) {
		uint8_t pon = 0, gpio = 1;
#if defined(PANDORA)
		if ((++pk_polls % 1500u) == 0) {        /* every 30 s: still polling */
			printf("PANDORA KEYS: %u polls\n", pk_polls);
		}
#endif
		bool pok = fk_read(fk_pon_apid, FK_PON_RT, &pon);
#if defined(PANDORA)
		bool up = false, gok = pk_tlmm != 0 && pk_volup(&up);
		gpio = up ? 0 : 1;
		bool gpio_used = pk_tlmm != 0;
#else
		bool gok = fk_read(fk_gpio_apid, 0x10, &gpio);
		bool gpio_used = fk_gpio_apid != FK_NO_APID;
#endif
		bool ok[3] = {pok, gok, pok};
		int now[3] = {!!(pon & FK_PON_PWR), !(gpio & 1u), !!(pon & FK_PON_RESIN)};
		if ((fk_pon_apid != FK_NO_APID && !pok) ||
		    (gpio_used && !gok)) {
			if ((errors++ % 250u) == 0) {
				printf("FUXI KEYS: read error pon-ok=%d gpio-ok=%d st=%#x\n",
				    pok, gok, fk_last_status);
			}
		} else {
			errors = 0;
		}
		for (int k = 0; k < 3; ++k) {
			/* Three equal samples 20 ms apart (60 ms) before a change counts: USB
			 * unplug perturbs the PMK8550 pon RT_STS for two polls and was seen as
			 * a phantom power key that restarted SpringBoard (unplug hang report). */
			if (!ok[k]) {
				continue;
			}
			if (now[k] != state[k]) {
				hold[k] = (now[k] == last[k]) ? hold[k] + 1 : 1;
				if (hold[k] >= 3) {
					state[k] = now[k];
					hold[k] = 0;
					printf("FUXI KEYS: %s %s (pon=%#x gpio=%#x)\n", names[k],
					    state[k] ? "down" : "up", pon, gpio);
					fuxi_perf_input();
					sweet_hid_key(k, state[k]);
				}
			} else {
				hold[k] = 0;
			}
			last[k] = now[k];
		}
#if defined(PANDORA)
		/* 0308: two keys held together: one screen shot (0309: any two; power + volume up is the iPhone's, power +
		 * volume down Android's). The keys still go to iOS. */
		const bool chord = state[0] + state[1] + state[2] >= 2;
		if (chord && !shot_chord) {
			printf("PANDORA KEYS: %s%s%s: screen shot\n", state[0] ? "power " : "", state[1] ? "volume-up " : "",
			    state[2] ? "volume-down" : "");
			pandora_shot_request();
		}
		shot_chord = chord;
#endif
		fk_sleep(20);
	}
out:
	printf("FUXI KEYS: stopped\n");
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

void
fuxi_keys_init(void)
{
#if defined(PANDORA)
	/* 17 Pro: pk_setup() (SPMI arbiter v8, TLMM GPIO 101). Off with fuxikeys=0. */
	int enabled = 1;
#else
	int enabled = 1;
#endif
	thread_t thread;
	if (fk_started) {
		return;
	}
	fk_started = true;
	(void)PE_parse_boot_argn("fuxikeys", &enabled, sizeof(enabled));
	if (!enabled) {
		printf("FUXI KEYS: disabled\n");
		return;
	}
	if (kernel_thread_start(fk_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("FUXI KEYS: kernel_thread_start failed\n");
	}
}
#endif /* FUXI */
