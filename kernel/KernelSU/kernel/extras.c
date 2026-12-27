#include <linux/security.h>
#include <linux/atomic.h>
#include <linux/version.h>

#include "policy/feature.h"
#include "uapi/feature.h"
#include "klog.h"
#include "ksu.h"
#include "runtime/ksud.h"
#include "infra/seccomp_cache.h"

static atomic_t disable_spoof = ATOMIC_INIT(1);

void ksu_avc_spoof_enable(void);
void ksu_avc_spoof_disable(void);

static bool ksu_avc_spoof_enabled = true;
static bool boot_completed = false;

/*
 * Contexts whose appearance as the target of an AVC record would expose the
 * root framework. Denials aimed at them are dropped from the audit stream.
 *
 * Rewriting the target sid to a "plausible" app label is what the old
 * implementation did (su -> priv_app), and that is itself a fingerprint:
 * detector suites flag the resulting impossible tcontext as an audit rewrite
 * ("fake tcontext: priv_app alias"). Dropping the record leaves nothing behind
 * and hides the hidden types just as well.
 */
static const char *const ksu_hidden_contexts[] = {
	"u:r:su:s0",
	"u:r:magisk:s0",
	"u:r:ksu:s0",
	"u:r:adbroot:s0",
	"u:object_r:ksu_file:s0",
	"u:object_r:lsposed_file:s0",
	"u:object_r:xposed_data:s0",
	"u:object_r:xposed_file:s0",
};

static u32 ksu_hidden_sids[ARRAY_SIZE(ksu_hidden_contexts)];
static int ksu_hidden_sid_count;

static int avc_spoof_feature_get(u64 *value)
{
	*value = ksu_avc_spoof_enabled ? 1 : 0;
	return 0;
}

static int avc_spoof_feature_set(u64 value)
{
	bool enable = value != 0;

	if (enable == ksu_avc_spoof_enabled) {
		pr_info("avc_spoof: no need to change\n");
		return 0;
	}

	ksu_avc_spoof_enabled = enable;

	if (boot_completed) {
		if (enable) {
			ksu_avc_spoof_enable();
		} else {
			ksu_avc_spoof_disable();
		}
	}

	pr_info("avc_spoof: set to %d\n", enable);

	return 0;
}

static const struct ksu_feature_handler avc_spoof_handler = {
	.feature_id = KSU_FEATURE_AVC_SPOOF,
	.name = "avc_spoof",
	.get_handler = avc_spoof_feature_get,
	.set_handler = avc_spoof_feature_set,
};

static int ksu_cache_hidden_sids(void)
{
	int i, count = 0;

	ksu_hidden_sid_count = 0;

	for (i = 0; i < ARRAY_SIZE(ksu_hidden_contexts); i++) {
		const char *ctx = ksu_hidden_contexts[i];
		u32 sid;

		if (ksu_security_secctx_to_secid(ctx, strlen(ctx), &sid))
			continue;

		ksu_hidden_sids[count++] = sid;
	}

	ksu_hidden_sid_count = count;

	return count ? 0 : -ENOENT;
}

/**
 * ksu_avc_audit_suppressed - should this AVC record be dropped?
 * @ssid: source sid of the denial
 * @tsid: target sid of the denial
 * @tclass: target class of the denial
 *
 * Called from slow_avc_audit() before anything is formatted, so a hidden
 * target never reaches the kernel audit log, logd, or any in-app reader.
 */
bool ksu_avc_audit_suppressed(u32 ssid, u32 tsid, u16 tclass)
{
	int i;

	if (atomic_read(&disable_spoof) || !ksu_hidden_sid_count)
		return false;

	for (i = 0; i < ksu_hidden_sid_count; i++) {
		if (tsid == ksu_hidden_sids[i])
			return true;
	}

	return false;
}

void ksu_avc_spoof_disable(void)
{
	atomic_set(&disable_spoof, 1);
	pr_info("avc_spoof/exit: audit suppression disabled!\n");
}

void ksu_avc_spoof_enable(void)
{
	if (ksu_cache_hidden_sids()) {
		pr_info("avc_spoof/init: no hidden contexts resolved, disabled\n");
		return;
	}

	atomic_set(&disable_spoof, 0);

	pr_info("avc_spoof/init: suppressing audits for %d hidden context(s)\n",
		ksu_hidden_sid_count);
}

void ksu_avc_spoof_late_init(void)
{
	boot_completed = true;

	if (ksu_avc_spoof_enabled) {
		ksu_avc_spoof_enable();
	}
}

void __init ksu_avc_spoof_init(void)
{
	if (ksu_register_feature_handler(&avc_spoof_handler)) {
		pr_err("Failed to register avc spoof feature handler\n");
	}
}

void __exit ksu_avc_spoof_exit(void)
{
	if (ksu_avc_spoof_enabled) {
		ksu_avc_spoof_disable();
	}
	ksu_unregister_feature_handler(KSU_FEATURE_AVC_SPOOF);
}
