/* SPDX-License-Identifier: GPL-2.0-only */
/* MT6765 stock launcher derives type from byte 31 and clears byte 24
 * when passing the 24-bit EMI offset in WMT_IOCTL_SET_ROM_PATCH_INFO.
 * The first byte of that field encodes image information on this SKU.
 */
static bool c4_required_ram(unsigned int type)
{
	return type == WMTDRV_TYPE_BT || type == WMTDRV_TYPE_WIFI ||
	       type == WMTDRV_TYPE_WMT;
}

static bool c4_rom_range(unsigned int type, const unsigned char *image,
			 unsigned int size, unsigned int off, u64 limit)
{
	unsigned int expected;

	if (!image || size <= sizeof(struct wmt_rom_patch) ||
	    memcmp(image + 16, "ALPS", 4) || image[31] != type)
		return false;
	switch (type) {
	case WMTDRV_TYPE_BT:
		expected = 0x80000;
		break;
	case WMTDRV_TYPE_WIFI:
		expected = 0x140000;
		break;
	case WMTDRV_TYPE_WMT:
		expected = 0;
		break;
	default:
		return false;
	}
	if (off != expected || image[27] != 0xf0 ||
	    (((unsigned int)image[26] << 16) | (image[25] << 8)) != expected ||
	    off >= limit || size - sizeof(struct wmt_rom_patch) >= limit - off)
		return false;
	/* Keep images out of the next C4 region, even with a larger reservation. */
	switch (type) {
	case WMTDRV_TYPE_BT:
		return size == 571025;
	case WMTDRV_TYPE_WIFI:
		return size == 196084;
	default:
		return size == 105916;
	}
}
