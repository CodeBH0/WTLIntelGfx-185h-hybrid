// SPDX-License-Identifier: MIT
/*
 * XeGfx stages 4 and 5: after i915 attaches, report whether its GTs are usable (probe returns 0 even when GuC
 * loading failed and the GT was wedged), then run one kernel-context request on every uabi engine (stage 5), then
 * have every engine write a dword the CPU can read back (stage 6).
 * <wtl> project: xegfx | author: watchthelight </wtl>
 */
#include <linux/pci.h>
#include <linux/string.h>

#include "i915_drv.h"
#include "i915_request.h"
#include "gt/intel_engine.h"
#include "gt/intel_engine_pm.h"
#include "gt/intel_gt_pm.h"
#include "gt/intel_gpu_commands.h"
#include "gt/intel_ring.h"
#include "gt/intel_gt.h"
#include "gt/intel_rps.h"
#include "gt/uc/intel_uc.h"
#include "gt/uc/intel_guc_slpc.h"
#include "gt/intel_gtt.h"
#include "i915_gem_gtt.h"

#include "xg_i915.h"

int xg_slpc_waitboost = 1;
int xg_slpc_hold_ms = 250;

static struct delayed_work xg_boost_decay;
static struct workqueue_struct *xg_boost_wq;
static struct intel_guc_slpc *xg_boost_slpc;
static atomic_t xg_boost_held = ATOMIC_INIT(0);
static atomic_t xg_boost_inited = ATOMIC_INIT(0);
static unsigned long xg_boost_last_jiffies;

static void
xg_boost_decay_fn(struct work_struct *w)
{
	struct intel_guc_slpc *slpc = READ_ONCE(xg_boost_slpc);
	struct workqueue_struct *wq = READ_ONCE(xg_boost_wq);
	int ms = xg_slpc_hold_ms;
	unsigned long hold = msecs_to_jiffies(ms < 20 ? 20 : ms);
	unsigned long last = READ_ONCE(xg_boost_last_jiffies);
	unsigned long now = jiffies;

	if (!slpc || !wq) {
		atomic_set(&xg_boost_held, 0);
		return;
	}
	if (time_before(now, last + hold)) {
		queue_delayed_work(wq, &xg_boost_decay, (last + hold) - now);
		return;
	}
	intel_guc_slpc_dec_waiters(slpc);
	atomic_set(&xg_boost_held, 0);
	/* Re-arm if a new GPU wait arrived while we were releasing */
	last = READ_ONCE(xg_boost_last_jiffies);
	if (xg_slpc_waitboost && xg_slpc_hold_ms > 0 && time_before(jiffies, last + hold) &&
	    atomic_cmpxchg(&xg_boost_held, 0, 1) == 0) {
		if (!atomic_fetch_inc(&slpc->num_waiters))
			queue_work(wq, &slpc->boost_work);
		queue_delayed_work(wq, &xg_boost_decay, hold);
	}
}

void
xg_i915_slpc_touch(struct intel_gt *gt, struct i915_request *rq)
{
	struct intel_guc_slpc *slpc;
	struct workqueue_struct *wq;
	int ms = xg_slpc_hold_ms;

	if (!gt)
		return;
	if (ms <= 0 || !intel_uc_uses_guc_slpc(&gt->uc)) {
		if (rq)
			intel_rps_boost(rq);
		return;
	}
	slpc = &gt->uc.guc.slpc;
	if (slpc->min_freq_softlimit >= slpc->boost_freq)
		return;
	if (atomic_read(&xg_boost_inited) != 2)
		return;
	WRITE_ONCE(xg_boost_last_jiffies, jiffies);
	if (atomic_read(&xg_boost_held) != 0)
		return;
	wq = READ_ONCE(xg_boost_wq);
	if (!wq || READ_ONCE(xg_boost_slpc) != slpc)
		return;
	if (atomic_cmpxchg(&xg_boost_held, 0, 1) == 0) {
		if (!atomic_fetch_inc(&slpc->num_waiters))
			queue_work(wq, &slpc->boost_work);
		queue_delayed_work(wq, &xg_boost_decay, msecs_to_jiffies(ms < 20 ? 20 : ms));
	}
}

static struct drm_i915_private *
xg_i915_find(struct pci_dev **pdevp)
{
	struct pci_dev *pdev = NULL;

	while ((pdev = lkpi_pci_get_device(PCI_VENDOR_ID_INTEL, PCI_ANY_ID, pdev)) != NULL)
		if (pdev_to_i915(pdev) != NULL) {
			*pdevp = pdev;
			return (pdev_to_i915(pdev));
		}
	return (NULL);
}

int
xg_i915_state(struct xg_i915_state *st)
{
	struct drm_i915_private *i915;
	struct intel_engine_cs *engine;
	struct intel_uc_fw_ver *v;
	struct pci_dev *pdev;
	struct intel_gt *gt;
	unsigned int id;

	memset(st, 0, sizeof(*st));
	st->render_minor = -1;
	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (-ENODEV);
	for_each_gt(gt, i915, id) {
		st->gts++;
		if (intel_gt_is_wedged(gt))
			st->wedged |= 1 << id;
	}
	gt = to_gt(i915);
	st->guc_status = __intel_uc_fw_status(&gt->uc.guc.fw);
	st->huc_status = __intel_uc_fw_status(&gt->uc.huc.fw);
	st->gsc_status = __intel_uc_fw_status(&gt->uc.gsc.fw);
	st->guc_submission = intel_uc_uses_guc_submission(&gt->uc);
	v = &gt->uc.guc.fw.file_selected.ver;
	st->guc_ver = v->major << 16 | (v->minor & 0xff) << 8 | (v->patch & 0xff);
	for_each_uabi_engine(engine, i915)
		st->engines++;
	if (i915->drm.render != NULL)
		st->render_minor = i915->drm.render->index;
	pci_dev_put(pdev);
	return (0);
}

int
xg_i915_gtawake(int level)
{
	struct drm_i915_private *i915;
	struct pci_dev *pdev;
	struct intel_gt *gt;
	unsigned int id;
	int n = 0;

	if (level <= 0)
		return (0);
	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (-ENODEV);
	/* what i915's forcewake_user debugfs file does on open; never released, the A/B runs to the next restart */
	for_each_gt(gt, i915, id) {
		atomic_inc(&gt->user_wakeref);
		intel_gt_pm_get_untracked(gt);
		if (level >= 2)
			intel_uncore_forcewake_user_get(gt->uncore);
		n++;
	}
	pci_dev_put(pdev);
	printf("xegfx: gtawake %d held on %d GTs\n", level, n);
	return (n);
}

int
xg_i915_exec(struct xg_i915_exec *ex, int timeout_ms)
{
	struct drm_i915_private *i915;
	struct intel_engine_cs *engine;
	struct i915_request *rq;
	struct pci_dev *pdev;
	ktime_t t0;
	long t;
	int n;

	memset(ex, 0, sizeof(*ex));
	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (-ENODEV);
	for_each_uabi_engine(engine, i915) {
		if ((n = ex->engines) >= XG_I915_MAX_ENGINES)
			break;
		ex->engines++;
		strscpy(ex->name[n], engine->name, sizeof(ex->name[n]));
		t0 = ktime_get();
		rq = intel_engine_create_kernel_request(engine);
		if (IS_ERR(rq)) {
			ex->err[n] = PTR_ERR(rq);
			continue;
		}
		i915_request_get(rq);
		i915_request_add(rq);
		t = i915_request_wait(rq, 0, msecs_to_jiffies(timeout_ms));
		ex->ns[n] = ktime_to_ns(ktime_sub(ktime_get(), t0));
		i915_request_put(rq);
		if (t < 0)
			ex->err[n] = (int)t;
		else
			ex->done++;
	}
	pci_dev_put(pdev);
	return (0);
}

/* a slot past i915's own status page users (I915_GEM_HWS_SCRATCH is only written on gen2-6) */
#define XG_HWS_SLOT	(I915_GEM_HWS_SCRATCH + 1)

int
xg_i915_store(struct xg_i915_store *sd, int timeout_ms)
{
	struct drm_i915_private *i915;
	struct intel_engine_cs *engine;
	struct i915_request *rq;
	struct pci_dev *pdev;
	u32 *cs, *slot;
	long t;
	int n;

	memset(sd, 0, sizeof(*sd));
	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (-ENODEV);
	for_each_uabi_engine(engine, i915) {
		if (!intel_engine_can_store_dword(engine))
			continue;
		if ((n = sd->engines) >= XG_I915_MAX_ENGINES)
			break;
		sd->engines++;
		strscpy(sd->name[n], engine->name, sizeof(sd->name[n]));
		sd->want[n] = 0x58670000 | (n << 8) | engine->uabi_class;
		slot = &engine->status_page.addr[XG_HWS_SLOT];
		intel_write_status_page(engine, XG_HWS_SLOT, 0);
		rq = intel_engine_create_kernel_request(engine);
		if (IS_ERR(rq)) {
			sd->err[n] = PTR_ERR(rq);
			continue;
		}
		cs = intel_ring_begin(rq, 4);
		if (IS_ERR(cs)) {
			sd->err[n] = PTR_ERR(cs);
			i915_request_add(rq);
			continue;
		}
		*cs++ = MI_STORE_DWORD_IMM_GEN4 | MI_USE_GGTT;
		*cs++ = i915_ggtt_offset(engine->status_page.vma) + XG_HWS_SLOT * sizeof(u32);
		*cs++ = 0;
		*cs++ = sd->want[n];
		intel_ring_advance(rq, cs);
		i915_request_get(rq);
		i915_request_add(rq);
		t = i915_request_wait(rq, 0, msecs_to_jiffies(timeout_ms));
		i915_request_put(rq);
		drm_clflush_virt_range(slot, sizeof(*slot));
		sd->got[n] = intel_read_status_page(engine, XG_HWS_SLOT);
		if (t < 0)
			sd->err[n] = (int)t;
		else if (sd->got[n] != sd->want[n])
			sd->err[n] = -EIO;
		else
			sd->ok++;
	}
	pci_dev_put(pdev);
	return (0);
}

/*
 * With display disabled i915 never takes over the firmware's plane, so the GGTT range the boot surface scans out of
 * is free for the next pin: once WindowServer composites into it (X6), a context or ring placed there means our
 * frame copy writes over GPU state (N-251, N-255 froze about a minute in). Reserve it, PTEs left as they are.
 */
int
xg_i915_reserve_bootfb(unsigned long long offset, unsigned long long size)
{
	static struct drm_mm_node node;
	struct drm_i915_private *i915;
	struct pci_dev *pdev;
	struct i915_ggtt *ggtt;
	int err;

	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (-ENODEV);
	if (drm_mm_node_allocated(&node))
		return (0);
	ggtt = to_gt(i915)->ggtt;
	offset = round_down(offset, I915_GTT_PAGE_SIZE);
	size = round_up(size, I915_GTT_PAGE_SIZE);
	mutex_lock(&ggtt->vm.mutex);
	err = i915_gem_gtt_reserve(&ggtt->vm, NULL, &node, size, offset, I915_COLOR_UNEVICTABLE, PIN_NOEVICT);
	mutex_unlock(&ggtt->vm.mutex);
	return (err);
}

int
xg_i915_slpc_set_ignore_eff(int on)
{
	struct drm_i915_private *i915;
	struct pci_dev *pdev;
	struct intel_gt *gt;
	unsigned int id;
	int err = 0;

	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (-ENODEV);
	for_each_gt(gt, i915, id) {
		if (intel_uc_uses_guc_slpc(&gt->uc)) {
			if (id == 0 && atomic_cmpxchg(&xg_boost_inited, 0, 1) == 0) {
				INIT_DELAYED_WORK(&xg_boost_decay, xg_boost_decay_fn);
				WRITE_ONCE(xg_boost_slpc, &gt->uc.guc.slpc);
				WRITE_ONCE(xg_boost_wq, i915->unordered_wq);
				atomic_set(&xg_boost_inited, 2);
			}
			int r = intel_guc_slpc_set_ignore_eff_freq(&gt->uc.guc.slpc, on != 0);
			if (r && !err)
				err = r;
		}
	}
	pci_dev_put(pdev);
	return (err);
}

int
xg_i915_slpc_get_ignore_eff(void)
{
	struct drm_i915_private *i915;
	struct pci_dev *pdev;
	struct intel_gt *gt;
	int val = 0;

	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (0);
	gt = to_gt(i915);
	if (gt && intel_uc_uses_guc_slpc(&gt->uc))
		val = gt->uc.guc.slpc.ignore_eff_freq ? 1 : 0;
	pci_dev_put(pdev);
	return (val);
}

int
xg_i915_slpc_set_min_mhz(int mhz)
{
	struct drm_i915_private *i915;
	struct pci_dev *pdev;
	struct intel_gt *gt;
	unsigned int id;
	int err = 0;

	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (-ENODEV);
	for_each_gt(gt, i915, id) {
		if (intel_uc_uses_guc_slpc(&gt->uc)) {
			struct intel_guc_slpc *slpc = &gt->uc.guc.slpc;
			u32 v = (u32)(mhz <= 0 ? (int)slpc->min_freq : mhz);
			if (v < slpc->min_freq)
				v = slpc->min_freq;
			if (slpc->rp0_freq && v > slpc->rp0_freq)
				v = slpc->rp0_freq;
			int r = intel_guc_slpc_set_min_freq(slpc, v);
			if (r && !err)
				err = r;
		}
	}
	pci_dev_put(pdev);
	return (err);
}

int
xg_i915_slpc_get_min_mhz(void)
{
	struct drm_i915_private *i915;
	struct pci_dev *pdev;
	struct intel_gt *gt;
	int val = 0;

	if ((i915 = xg_i915_find(&pdev)) == NULL)
		return (0);
	gt = to_gt(i915);
	if (gt && intel_uc_uses_guc_slpc(&gt->uc))
		val = (int)gt->uc.guc.slpc.min_freq_softlimit;
	pci_dev_put(pdev);
	return (val);
}

void
xg_i915_gt_freq_diag(char *buf, unsigned long len)
{
	struct drm_i915_private *i915;
	struct pci_dev *pdev;
	struct intel_gt *gt;

	if ((i915 = xg_i915_find(&pdev)) == NULL) {
		snprintf(buf, len, "no i915");
		return;
	}
	gt = to_gt(i915);
	if (!gt) {
		snprintf(buf, len, "no gt");
		pci_dev_put(pdev);
		return;
	}
	u32 cur = intel_rps_read_actual_frequency_fw(&gt->rps);
	if (intel_uc_uses_guc_slpc(&gt->uc)) {
		struct intel_guc_slpc *slpc = &gt->uc.guc.slpc;
		snprintf(buf, len,
		    "cur %u MHz (rp0 %u rp1 %u rpn %u) soft %u..%u boost %u eff_ign %d wb %d boosts %u waiters %d",
		    cur, slpc->rp0_freq, slpc->rp1_freq, slpc->min_freq,
		    slpc->min_freq_softlimit, slpc->max_freq_softlimit, slpc->boost_freq,
		    slpc->ignore_eff_freq ? 1 : 0, xg_slpc_waitboost,
		    slpc->num_boosts, atomic_read(&slpc->num_waiters));
	} else {
		snprintf(buf, len, "cur %u MHz (slpc off)", cur);
	}
	pci_dev_put(pdev);
}
