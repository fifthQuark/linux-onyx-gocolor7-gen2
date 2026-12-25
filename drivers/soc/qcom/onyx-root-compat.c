// SPDX-License-Identifier: GPL-2.0-only
/*
 * Restore the board's root compatible/model on Onyx tablets.
 *
 * The Onyx ABL always applies a stock dtbo overlay and copies the overlay's root
 * "compatible" and "model" over ours ("qcom,lagoon-mtp", "qcom,lagoon", "qcom,mtp"), so
 * machine-matched tables (UBWC config, cpufreq-dt blocklist, ...) no longer see
 * "qcom,sm6350". The DT keeps the real values in "onyx,root-compatible" and
 * "onyx,root-model", which ABL leaves alone; put them back before devices are created.
 * ABL's compatible strings are kept at the end of the list.
 */
#include <linux/init.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>

static int __init onyx_root_fixup(void)
{
	struct device_node *root = of_find_node_by_path("/");
	const struct property *want, *have, *wmodel;
	struct property *p;
	int len;

	if (!root)
		return 0;
	want = of_find_property(root, "onyx,root-compatible", NULL);
	if (!want || !want->length)
		goto out;
	have = of_find_property(root, "compatible", NULL);
	if (have && have->length >= want->length && !memcmp(have->value, want->value, want->length))
		goto model;	/* already ours */

	len = want->length + (have ? have->length : 0);
	p = kzalloc(sizeof(*p) + len, GFP_KERNEL);
	if (!p)
		goto out;
	p->name = kstrdup("compatible", GFP_KERNEL);
	p->value = p + 1;
	p->length = len;
	memcpy(p->value, want->value, want->length);
	if (have)
		memcpy(p->value + want->length, have->value, have->length);
	if (!p->name || of_update_property(root, p)) {
		pr_warn("onyx-root-compat: could not restore root compatible\n");
		goto out;
	}
	pr_info("onyx-root-compat: root compatible restored to \"%s\" (+ABL entries)\n",
		(const char *)want->value);
model:
	wmodel = of_find_property(root, "onyx,root-model", NULL);
	if (wmodel && wmodel->length) {
		p = kzalloc(sizeof(*p) + wmodel->length, GFP_KERNEL);
		if (p) {
			p->name = kstrdup("model", GFP_KERNEL);
			p->value = p + 1;
			p->length = wmodel->length;
			memcpy(p->value, wmodel->value, wmodel->length);
			if (p->name)
				of_update_property(root, p);
		}
	}
out:
	of_node_put(root);
	return 0;
}
/* before of_platform_default_populate_init (arch_initcall_sync) */
core_initcall(onyx_root_fixup);
