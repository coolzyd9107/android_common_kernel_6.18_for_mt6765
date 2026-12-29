/* SPDX-License-Identifier: GPL-2.0-only */
/* Only the five C4 stock TPD states have this direction encoding.
 * Match before the pinctrl core has applied any mux or configuration.
 */
#define C4_TPD_OUTPUT (PIN_CONFIG_END + 7)
#define C4_TPD_INPUT (PIN_CONFIG_END + 6)
struct c4_tpd_state {
	const char *path, *property, *name, *level;
	unsigned int pin;
	bool high;
};
static const struct c4_tpd_state c4_tpd_states[] = {
	{"/pinctrl@1000b000/eint1touch@0/pins_cmd_dat", "pinctrl-1", "state_eint_as_int", "bias-disable", 0, false},
	{"/pinctrl@1000b000/eintoutput0/pins_cmd_dat", "pinctrl-2", "state_eint_output0", "output-low", 0, false},
	{"/pinctrl@1000b000/eintoutput1/pins_cmd_dat", "pinctrl-3", "state_eint_output1", "output-high", 0, true},
	{"/pinctrl@1000b000/rstoutput0/pins_cmd_dat", "pinctrl-4", "state_rst_output0", "output-low", 174, false},
	{"/pinctrl@1000b000/rstoutput1/pins_cmd_dat", "pinctrl-5", "state_rst_output1", "output-high", 174, true},
};

static int c4_tpd_convert(unsigned int i, u32 mux, u32 sr, unsigned long *config,
			  unsigned int *count)
{
	const struct c4_tpd_state *s;
	unsigned long first;

	if (i >= ARRAY_SIZE(c4_tpd_states) || *count != 2 || !config)
		return -EINVAL;
	s = &c4_tpd_states[i];
	first = pinconf_to_config_packed(i ? PIN_CONFIG_LEVEL : PIN_CONFIG_BIAS_DISABLE,
					 s->high);
	if (mux != s->pin << 8 || sr != !!i || config[0] != first ||
	    config[1] != pinconf_to_config_packed(PIN_CONFIG_SLEW_RATE, sr))
		return -EINVAL;
	if (i) {
		config[0] = pinconf_to_config_packed(C4_TPD_OUTPUT, s->high);
		*count = 1;
	} else
		/* IES is separate. Only the verified EINT0 state selects input. */
		config[1] = pinconf_to_config_packed(C4_TPD_INPUT, 0);
	return 0;
}

static int c4_tpd_config(struct device_node *node, unsigned long *configs,
			 unsigned int *count)
{
	struct device_node *tp, *child;
	bool match;
	unsigned int i;
	int ret = -EINVAL, len;
	const struct c4_tpd_state *s;
	u32 ph, mux, sr;
	struct property *prop;

	if (!of_device_is_compatible(of_root, "keenplus,c4"))
		return 0;
	for (i = 0; i < ARRAY_SIZE(c4_tpd_states); ++i) {
		child = of_find_node_by_path(c4_tpd_states[i].path);
		match = child == node;
		of_node_put(child);
		if (match)
			break;
	}
	if (i == ARRAY_SIZE(c4_tpd_states))
		return 0;
	s = &c4_tpd_states[i];
	tp = of_find_node_by_path("/touch");
	if (!tp)
		return -EINVAL;
	if (!of_device_is_compatible(tp, "mediatek,cap_touch") ||
	    !of_device_is_compatible(node->parent->parent, "mediatek,mt6765-pinctrl") ||
	    of_property_match_string(tp, "pinctrl-names", s->name) != i + 1 ||
	    !of_find_property(tp, s->property, &len) || len != 4 ||
	    of_property_read_u32(tp, s->property, &ph) ||
	    !ph || ph != node->parent->phandle ||
	    !of_find_property(node, s->level, &len) || len != 0 ||
	    !of_find_property(node, "pinmux", &len) || len != 4 ||
	    of_property_read_u32(node, "pinmux", &mux) ||
	    !of_find_property(node, "slew-rate", &len) || len != 4 ||
	    of_property_read_u32(node, "slew-rate", &sr))
		goto done;
	for (prop = node->properties; prop; prop = prop->next)
		if (strcmp(prop->name, s->level) && strcmp(prop->name, "pinmux") &&
		    strcmp(prop->name, "slew-rate") && strcmp(prop->name, "name"))
			goto done;
	ret = c4_tpd_convert(i, mux, sr, configs, count);
done:
	of_node_put(tp);
	return ret;
}

/* SPDX-License-Identifier: GPL-2.0-only */
/* Replay only the C4-specific TPD direction/level sequence. */
struct c4_tpd_op {
	bool level;
	u32 value;
};

static int c4_plan_tpd(unsigned int pin, u32 arg, bool output, struct c4_tpd_op ops[3])
{
	if (!output) {
		if (pin != 0 || arg)
			return -EINVAL;
		ops[0] = (struct c4_tpd_op){ false, 0 };
		return 1;
	}
	if ((pin != 0 && pin != 174) || arg > 1)
		return -EINVAL;
	ops[0] = (struct c4_tpd_op){ false, 1 };
	ops[1] = (struct c4_tpd_op){ true, arg };
	ops[2] = (struct c4_tpd_op){ false, 1 };
	return 3;
}
