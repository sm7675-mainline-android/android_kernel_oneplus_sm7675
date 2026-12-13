// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm ICE (Inline Crypto Engine) support.
 *
 * Copyright (c) 2014-2019, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2023 Qualcomm Innovation Center, Inc. All rights reserved.
 * Copyright 2019 Google LLC
 */

#include <linux/blk-crypto-profile.h>
#include <soc/qcom/ice.h>
#include "ufs-qcom.h"

static const struct blk_crypto_ll_ops ufs_qcom_crypto_ops;

int ufs_qcom_ice_init(struct ufs_qcom_host *host)
{
	struct ufs_hba *hba = host->hba;
	struct blk_crypto_profile *profile = &hba->crypto_profile;
	struct device *dev = hba->dev;
	struct qcom_ice *ice;
	union ufs_crypto_capabilities caps;
	union ufs_crypto_cap_entry cap;
	int cap_idx = -1;
	int err;
	int i;

	ice = devm_of_qcom_ice_get(dev);
	if (ice == ERR_PTR(-EOPNOTSUPP)) {
		dev_warn(dev, "Disabling inline encryption support\n");
		hba->caps &= ~UFSHCD_CAP_CRYPTO;
		ice = NULL;
	}

	if (IS_ERR_OR_NULL(ice)) {
		hba->caps &= ~UFSHCD_CAP_CRYPTO;
		return PTR_ERR_OR_ZERO(ice);
	}

	host->ice = ice;

	caps.reg_val = cpu_to_le32(ufshcd_readl(hba, REG_UFS_CCAP));

	err = devm_blk_crypto_profile_init(dev, profile, caps.config_count + 1);
	if (err)
		return err;

	profile->ll_ops = ufs_qcom_crypto_ops;
	profile->max_dun_bytes_supported = 8;
	profile->key_types_supported = qcom_ice_get_supported_key_type(ice);
	profile->dev = dev;

	for (i = 0; i < caps.num_crypto_cap; i++) {
		cap.reg_val = cpu_to_le32(ufshcd_readl(hba,
						       REG_UFS_CRYPTOCAP +
						       i * sizeof(__le32)));
		if (cap.algorithm_id == UFS_CRYPTO_ALG_AES_XTS &&
		    cap.key_size == UFS_CRYPTO_KEY_SIZE_256) {
			profile->modes_supported[BLK_ENCRYPTION_MODE_AES_256_XTS] |=
				cap.sdus_mask * 512;
			if (cap_idx < 0)
				cap_idx = i;
		}
	}
	if (cap_idx >= 0)
		qcom_ice_set_cap_idx(ice, cap_idx);

	hba->caps |= UFSHCD_CAP_CRYPTO;
	hba->quirks |= UFSHCD_QUIRK_CUSTOM_CRYPTO_PROFILE;
	return 0;
}

int ufs_qcom_ice_resume(struct ufs_qcom_host *host)
{
	int ret;

	if (!(host->hba->caps & UFSHCD_CAP_CRYPTO) || !host->ice_suspended)
		return 0;

	ret = qcom_ice_resume(host->ice);
	if (!ret)
		host->ice_suspended = false;

	return ret;
}

static int ufs_qcom_ice_suspend(struct ufs_qcom_host *host)
{
	int ret;

	if (!(host->hba->caps & UFSHCD_CAP_CRYPTO) || host->ice_suspended)
		return 0;

	ret = qcom_ice_suspend(host->ice);
	if (!ret)
		host->ice_suspended = true;

	return ret;
}

static int ufs_qcom_ice_keyslot_program(struct blk_crypto_profile *profile,
					const struct blk_crypto_key *key,
					unsigned int slot)
{
	struct ufs_hba *hba = ufs_hba_from_crypto_profile(profile);
	struct ufs_qcom_host *host = ufshcd_get_variant(hba);
	union ufs_crypto_capabilities caps;
	union ufs_crypto_cap_entry cap;
	u32 data_unit_mask = key->crypto_cfg.data_unit_size / 512;
	int cap_idx;
	int err;

	if (host->reset_in_progress)
		return -EBUSY;

	ufshcd_hold(hba);
	caps.reg_val = cpu_to_le32(ufshcd_readl(hba, REG_UFS_CCAP));
	for (cap_idx = 0; cap_idx < caps.num_crypto_cap; cap_idx++) {
		cap.reg_val = cpu_to_le32(ufshcd_readl(hba,
				REG_UFS_CRYPTOCAP + cap_idx * sizeof(__le32)));
		if (key->crypto_cfg.crypto_mode == BLK_ENCRYPTION_MODE_AES_256_XTS &&
		    cap.algorithm_id == UFS_CRYPTO_ALG_AES_XTS &&
		    cap.key_size == UFS_CRYPTO_KEY_SIZE_256 &&
		    (cap.sdus_mask & data_unit_mask))
			break;
	}
	if (cap_idx == caps.num_crypto_cap) {
		err = -EOPNOTSUPP;
		goto out;
	}
	qcom_ice_set_cap_idx(host->ice, cap_idx);
	err = qcom_ice_program_key(host->ice, slot, key);
out:
	dev_info_ratelimited(hba->dev,
		"ICE keyslot: slot=%u cap=%d size=%u du=%u suspended=%d ret=%d\n",
		slot, cap_idx, key->size, key->crypto_cfg.data_unit_size,
		host->ice_suspended, err);
	ufshcd_release(hba);
	return err;
}

static int ufs_qcom_ice_keyslot_evict(struct blk_crypto_profile *profile,
				      const struct blk_crypto_key *key,
				      unsigned int slot)
{
	struct ufs_hba *hba = ufs_hba_from_crypto_profile(profile);
	struct ufs_qcom_host *host = ufshcd_get_variant(hba);
	int err;

	ufshcd_hold(hba);
	err = qcom_ice_evict_key(host->ice, slot);
	ufshcd_release(hba);
	return err;
}

static int ufs_qcom_ice_derive_sw_secret(struct blk_crypto_profile *profile,
					 const u8 *eph_key, size_t eph_key_size,
					 u8 sw_secret[BLK_CRYPTO_SW_SECRET_SIZE])
{
	struct ufs_hba *hba = ufs_hba_from_crypto_profile(profile);
	struct ufs_qcom_host *host = ufshcd_get_variant(hba);

	return qcom_ice_derive_sw_secret(host->ice, eph_key, eph_key_size,
					 sw_secret);
}

static int ufs_qcom_ice_import_key(struct blk_crypto_profile *profile,
				   const u8 *raw_key, size_t raw_key_size,
				   u8 lt_key[BLK_CRYPTO_MAX_HW_WRAPPED_KEY_SIZE])
{
	struct ufs_hba *hba = ufs_hba_from_crypto_profile(profile);
	struct ufs_qcom_host *host = ufshcd_get_variant(hba);

	return qcom_ice_import_key(host->ice, raw_key, raw_key_size, lt_key);
}

static int ufs_qcom_ice_generate_key(struct blk_crypto_profile *profile,
				     u8 lt_key[BLK_CRYPTO_MAX_HW_WRAPPED_KEY_SIZE])
{
	struct ufs_hba *hba = ufs_hba_from_crypto_profile(profile);
	struct ufs_qcom_host *host = ufshcd_get_variant(hba);

	return qcom_ice_generate_key(host->ice, lt_key);
}

static int ufs_qcom_ice_prepare_key(struct blk_crypto_profile *profile,
				    const u8 *lt_key, size_t lt_key_size,
				    u8 eph_key[BLK_CRYPTO_MAX_HW_WRAPPED_KEY_SIZE])
{
	struct ufs_hba *hba = ufs_hba_from_crypto_profile(profile);
	struct ufs_qcom_host *host = ufshcd_get_variant(hba);

	return qcom_ice_prepare_key(host->ice, lt_key, lt_key_size, eph_key);
}

static const struct blk_crypto_ll_ops ufs_qcom_crypto_ops = {
	.keyslot_program	= ufs_qcom_ice_keyslot_program,
	.keyslot_evict		= ufs_qcom_ice_keyslot_evict,
	.derive_sw_secret	= ufs_qcom_ice_derive_sw_secret,
	.import_key		= ufs_qcom_ice_import_key,
	.generate_key		= ufs_qcom_ice_generate_key,
	.prepare_key		= ufs_qcom_ice_prepare_key,
};

int ufs_qcom_ice_enable(struct ufs_qcom_host *host)
{
	int ret;

	if (!(host->hba->caps & UFSHCD_CAP_CRYPTO))
		return 0;

	ret = ufs_qcom_ice_resume(host);
	if (ret)
		return ret;

	return qcom_ice_enable(host->ice);
}

int ufs_qcom_ice_disable(struct ufs_qcom_host *host)
{
	return ufs_qcom_ice_suspend(host);
}

void ufs_qcom_ice_debug(struct ufs_qcom_host *host)
{
}
