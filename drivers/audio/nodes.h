/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_NODES_H
#define C4_NODES_H
static bool c4_node(struct device_node *n, const char *path, const char *compat)
{
	struct device_node *want;
	bool ok;

	if (!n || !of_device_is_compatible(of_root, "keenplus,c4"))
		return false;
	want = of_find_node_by_path(path);
	ok = want == n && of_device_is_available(n) && of_device_is_compatible(n, compat);
	of_node_put(want);
	return ok;
}
#endif
