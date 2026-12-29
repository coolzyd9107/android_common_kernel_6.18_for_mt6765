// SPDX-License-Identifier: GPL-2.0-only
/* One local clock lease. No SPM, INFRA or GPU writes in this unit. */
#define C4_400 399999939UL
#define C4_460 459999970UL
#define C4_XO  26000000UL
#define C4_PCW400 0x020f6276u
#define C4_PCW460 0x0211b13bu
static int cycle(struct board *b)
{
	int err, undo = 0, n;
	bool main_prepared = false, mux_prepared = false, leased = false;
	bool changed = false, pll_lease = false;

	if (clk_round_rate(b->main, 400000000) != C4_400 ||
	    clk_round_rate(b->main, 460000000) != C4_460 ||
	    clk_get_rate(b->sub) != C4_XO ||
	    sample(b, b->main, C4_460, C4_PCW460, false))
		return -EINVAL;
	err = vote(b);
	if (err)
		return err;
	err = clk_prepare_enable(b->main);
	if (err)
		return err;
	main_prepared = true;
	err = clk_prepare_enable(b->mux);
	if (err)
		goto out;
	mux_prepared = true;
	err = clk_rate_exclusive_get(b->mux);
	if (err)
		goto out;
	leased = true;
	err = sample(b, b->main, C4_460, C4_PCW460, true);
	if (err)
		goto out;
	err = clk_set_parent(b->mux, b->sub);
	if (err)
		goto out;
	err = sample(b, b->sub, C4_XO, C4_PCW460, true);
	if (err)
		goto restore;
	changed = true;
	err = clk_set_rate_exclusive(b->main, 400000000);
	if (err)
		goto restore;
	pll_lease = true;
	err = sample(b, b->sub, C4_XO, C4_PCW400, true);
	if (err)
		goto restore;
	err = clk_set_parent(b->mux, b->main);
	if (err)
		goto restore;
	for (n = 0; n < 3 && !err; n++) {
		if (n)
			usleep_range(10000, 11000);
		err = sample(b, b->main, C4_400, C4_PCW400, true);
	}
	if (!err) { b->ready=true; return 0; }
restore:
	if (b->hold)
		return err ?: -EUCLEAN;
	/* Never retune with the mux still on the PLL. */
	if (changed) {
		undo = clk_set_parent(b->mux, b->sub);
		if (!undo && sub_selected(b))
			undo = clk_set_rate(b->main, 460000000);
		else if (!undo)
			undo = -EIO;
	}
	if (!undo)
		undo = clk_set_parent(b->mux, b->main);
	if (!undo)
		undo = sample(b, b->main, C4_460, C4_PCW460, true);
	if (undo)
		err = undo;
out:
	if (pll_lease)
		clk_rate_exclusive_put(b->main);
	if (leased)
		clk_rate_exclusive_put(b->mux);
	if (mux_prepared)
		clk_disable_unprepare(b->mux);
	if (main_prepared)
		clk_disable_unprepare(b->main);
	return err;
}
