/* SPDX-License-Identifier: GPL-2.0-only */
/* Verified C4 normal boot operations. No power-cycle or firmware interface.
 * Callback 'rail' acquires a single reference on an already checked voltage,
 * never changes the programmed voltage. Caller releases its reference.
 */
static int c4_bringup(struct c4_panel *t)
{
	int rc, n;
	rc = c4_check_rail(t);
	if (rc)
		return rc;
	rc = c4_state(t, RESET_LOW);
	if (rc)
		return rc;
	c4_wait(100);
	rc = c4_acquire(t);
	if (rc) {
		c4_state(t, RESET_HIGH);
		return rc;
	}
	c4_wait(100);
	rc = c4_state(t, RESET_HIGH);
	if (rc)
		return rc;
	rc = c4_state(t, EINT_IN);
	if (rc)
		return rc;
	c4_wait(400);
	for (n = 0; n < 10; n++) {
		rc = c4_normal_start(t);
		if (rc == 2)
			break;
		if (rc > 0)
			return -EIO;
		if (n & 1)
			c4_wait(2);
	}
	if (rc != 2)
		return rc < 0 ? rc : -EIO;
	rc = c4_state(t, RESET_LOW);
	if (rc)
		return rc;
	c4_wait(20);
	rc = c4_state(t, RESET_HIGH);
	if (rc)
		return rc;
	c4_wait(200);
	return c4_state(t, EINT_IN);
}
