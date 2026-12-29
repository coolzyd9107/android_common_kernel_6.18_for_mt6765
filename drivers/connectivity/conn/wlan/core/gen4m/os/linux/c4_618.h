/* SPDX-License-Identifier: GPL-2.0-only */
/* Map cfg80211 6.18 callbacks onto the legacy Gen4M single-radio ABI. */
static int c4_add_key(struct wiphy *w, struct wireless_dev *d, int link,
		      u8 idx, bool pair, const u8 *mac, struct key_params *k)
{
	if (!d || !d->netdev || link > 0)
		return -EOPNOTSUPP;
	return mtk_cfg_add_key(w, d->netdev, link, idx, pair, mac, k);
}

static int c4_get_key(struct wiphy *w, struct wireless_dev *d, int link,
		      u8 idx, bool pair, const u8 *mac, void *cookie,
		      void (*callback)(void *, struct key_params *))
{
	if (!d || !d->netdev || link > 0)
		return -EOPNOTSUPP;
	return mtk_cfg_get_key(w, d->netdev, link, idx, pair, mac, cookie, callback);
}

static int c4_del_key(struct wiphy *w, struct wireless_dev *d, int link,
		      u8 idx, bool pair, const u8 *mac)
{
	if (!d || !d->netdev || link > 0)
		return -EOPNOTSUPP;
	return mtk_cfg_del_key(w, d->netdev, link, idx, pair, mac);
}

static int c4_set_default_mgmt_key(struct wiphy *w, struct wireless_dev *d,
				   int link, u8 idx)
{
	if (!d || !d->netdev || link > 0)
		return -EOPNOTSUPP;
	return mtk_cfg_set_default_mgmt_key(w, d->netdev, link, idx);
}

static int c4_get_station(struct wiphy *w, struct wireless_dev *d, const u8 *mac,
			  struct station_info *p)
{
	if (!d || !d->netdev)
		return -EOPNOTSUPP;
	return mtk_cfg_get_station(w, d->netdev, mac, p);
}

#if CFG_SUPPORT_TDLS
static int c4_add_station(struct wiphy *w, struct wireless_dev *d, const u8 *mac,
			  struct station_parameters *p)
{
	if (!d || !d->netdev)
		return -EOPNOTSUPP;
	return mtk_cfg_add_station(w, d->netdev, mac, p);
}

static int c4_change_station(struct wiphy *w, struct wireless_dev *d, const u8 *mac,
			     struct station_parameters *p)
{
	if (!d || !d->netdev)
		return -EOPNOTSUPP;
	return mtk_cfg_change_station(w, d->netdev, mac, p);
}
#endif

static int c4_del_station(struct wiphy *w, struct wireless_dev *d,
			  struct station_del_parameters *p)
{
	if (!d || !d->netdev)
		return -EOPNOTSUPP;
	return mtk_cfg_del_station(w, d->netdev, p);
}

static int c4_remain_on_channel(struct wiphy *w, struct wireless_dev *d,
				struct ieee80211_channel *ch, unsigned int ms,
				u64 *cookie, const u8 *rx)
{
	if (rx)
		return -EOPNOTSUPP;
	return mtk_cfg_remain_on_channel(w, d, ch, ms, cookie);
}

static int c4_start_radar_detection(struct wiphy *w, struct net_device *d,
				    struct cfg80211_chan_def *ch, u32 ms, int link)
{
	if (link > 0)
		return -EOPNOTSUPP;
	return mtk_cfg_start_radar_detection(w, d, ch, ms);
}

static int c4_change_beacon(struct wiphy *w, struct net_device *d,
			    struct cfg80211_ap_update *p)
{
	if (!p || p->fils_discovery.update || p->unsol_bcast_probe_resp.update ||
	    p->s1g_short_beacon.update)
		return -EOPNOTSUPP;
	return mtk_cfg_change_beacon(w, d, &p->beacon);
}

static int c4_set_wiphy_params(struct wiphy *w, int radio, u32 changed)
{
	if (radio > 0)
		return -EOPNOTSUPP;
	return mtk_cfg_set_wiphy_params(w, changed);
}

static int c4_set_txpower(struct wiphy *w, struct wireless_dev *d, int radio,
			  enum nl80211_tx_power_setting type, int mbm)
{
	if (radio > 0)
		return -EOPNOTSUPP;
	return mtk_cfg_set_txpower(w, d, type, mbm);
}

static int c4_get_txpower(struct wiphy *w, struct wireless_dev *d, int radio,
			  unsigned int link, int *dbm)
{
	if (radio > 0 || link)
		return -EOPNOTSUPP;
	return mtk_cfg_get_txpower(w, d, dbm);
}
