/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The module's own immutable, model-specific factory data is available on
 * the same terms as other built-in assets. For all other names keep the
 * framework's decision, including any error. Never retry a denial elsewhere.
 * Firmware consumers copy these bytes before editing the download buffer.
 */
struct c4_factory_resource {
	const char *name;
	struct firmware fw;
};

#include "c4-data.inc"

static int c4_request(const struct firmware **out, const char *name,
		      struct device *dev)
{
	unsigned int i;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (!name || !name[0])
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(c4_factory); ++i) {
		if (!strcmp(c4_factory[i].name, name)) {
			*out = &c4_factory[i].fw;
			return 0;
		}
	}
	return request_firmware(out, name, dev);
}

static void c4_release(const struct firmware *fw)
{
	unsigned int i;

	if (!fw)
		return;
	for (i = 0; i < ARRAY_SIZE(c4_factory); ++i)
		if (fw == &c4_factory[i].fw)
			return;
	release_firmware(fw);
}
