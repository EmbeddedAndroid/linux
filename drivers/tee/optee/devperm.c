// SPDX-License-Identifier: GPL-2.0-only
/*
 * Grants of protected buffers to devices through OP-TEE's device
 * permissions pseudo TA: the device is named by the path of its DT node,
 * OP-TEE maps the buffer for the device's secure stream and returns the
 * device address.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/device.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/tee_core.h>
#include <linux/uuid.h>

#include "optee_private.h"

#define PTA_DEVPERM_CMD_GET_DEVICE	0x0
#define PTA_DEVPERM_CMD_GRANT		0x1
#define PTA_DEVPERM_CMD_REVOKE		0x2
#define PTA_DEVPERM_CMD_RESET		0x4

/* The pseudo TA counts 4 KiB pages, whatever the kernel's page size */
#define DEVPERM_PAGE_SHIFT		12

#define TEEC_ERROR_ACCESS_DENIED	0xFFFF0001
#define TEEC_ERROR_BAD_STATE		0xFFFF0007

static const uuid_t pta_devperm_uuid =
	UUID_INIT(0xfebaa2b9, 0xe0a2, 0x42aa,
		  0xbf, 0x77, 0xef, 0xb2, 0x2e, 0x91, 0x90, 0xfe);

struct optee_devperm_dev {
	struct list_head link;
	struct device_node *np;
	u32 handle;
	u32 perm;
};

struct optee_devperm {
	/* Serializes the session and the device list */
	struct mutex mutex;
	bool tried;
	bool open;
	u32 session;
	struct list_head devs;
};

static int devperm_errno(int rc, u32 ret)
{
	if (rc)
		return rc;
	switch (ret) {
	case TEEC_SUCCESS:
		return 0;
	case TEEC_ERROR_ACCESS_DENIED:
		return -EPERM;
	case TEEC_ERROR_OUT_OF_MEMORY:
		return -ENOSPC;
	case TEEC_ERROR_ITEM_NOT_FOUND:
	case TEEC_ERROR_BAD_STATE:
		return -ENODEV;
	case TEEC_ERROR_BAD_PARAMETERS:
		return -EINVAL;
	default:
		return -EIO;
	}
}

static int devperm_invoke(struct optee *optee, u32 func,
			  struct tee_param *param, u32 nparam)
{
	struct tee_ioctl_invoke_arg arg = {
		.func = func,
		.session = optee->devperm->session,
		.num_params = nparam,
	};
	int rc = tee_client_invoke_func(optee->ctx, &arg, param);

	return devperm_errno(rc, arg.ret);
}

/*
 * The first use opens the session and revokes what a previous kernel
 * granted (kexec). Without the pseudo TA, -EOPNOTSUPP.
 */
static int devperm_session(struct optee *optee)
{
	struct optee_devperm *dp = optee->devperm;
	struct tee_ioctl_open_session_arg arg = {
		.clnt_login = TEE_IOCTL_LOGIN_REE_KERNEL,
	};
	int rc;

	if (dp->tried)
		return dp->open ? 0 : -EOPNOTSUPP;
	dp->tried = true;

	export_uuid(arg.uuid, &pta_devperm_uuid);
	rc = tee_client_open_session(optee->ctx, &arg, NULL);
	if (rc || arg.ret != TEEC_SUCCESS)
		return -EOPNOTSUPP;
	dp->session = arg.session;
	dp->open = true;

	rc = devperm_invoke(optee, PTA_DEVPERM_CMD_RESET, NULL, 0);
	if (rc)
		pr_warn("optee: device permissions: reset: %d\n", rc);
	return 0;
}

static int devperm_get_device(struct optee *optee, struct device *dev,
			      u32 *handle, u32 *perm)
{
	struct optee_devperm *dp = optee->devperm;
	struct tee_param param[2] = { };
	struct optee_devperm_dev *d;
	struct tee_shm *shm;
	char *path;
	size_t len;
	int rc;

	list_for_each_entry(d, &dp->devs, link) {
		if (d->np == dev->of_node) {
			*handle = d->handle;
			*perm = d->perm;
			return 0;
		}
	}

	path = kasprintf(GFP_KERNEL, "%pOF", dev->of_node);
	if (!path)
		return -ENOMEM;
	len = strlen(path) + 1;
	shm = tee_shm_alloc_kernel_buf(optee->ctx, len);
	if (IS_ERR(shm)) {
		kfree(path);
		return PTR_ERR(shm);
	}
	memcpy(tee_shm_get_va(shm, 0), path, len);

	param[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
	param[0].u.memref.shm = shm;
	param[0].u.memref.size = len;
	param[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT;
	rc = devperm_invoke(optee, PTA_DEVPERM_CMD_GET_DEVICE, param, 2);
	tee_shm_free(shm);
	if (rc) {
		dev_warn(dev, "secure world does not know %s: %d\n", path, rc);
		kfree(path);
		return rc;
	}
	kfree(path);

	d = kzalloc_obj(*d);
	if (!d)
		return -ENOMEM;
	d->np = of_node_get(dev->of_node);
	d->handle = param[1].u.value.a;
	d->perm = param[1].u.value.b;
	list_add(&d->link, &dp->devs);
	*handle = d->handle;
	*perm = d->perm;
	return 0;
}

/* Whether the pseudo TA is there; opens the session on the first call */
bool optee_devperm_available(struct optee *optee)
{
	struct optee_devperm *dp = optee->devperm;
	int rc;

	if (!dp)
		return false;
	mutex_lock(&dp->mutex);
	rc = devperm_session(optee);
	mutex_unlock(&dp->mutex);
	return !rc;
}

int optee_devperm_grant(struct optee *optee, struct device *dev,
			struct sg_table *sgt, dma_addr_t *dev_addr, u64 *cookie)
{
	struct optee_devperm *dp = optee->devperm;
	phys_addr_t pa = sg_phys(sgt->sgl);
	struct tee_param param[4] = { };
	struct scatterlist *sg;
	size_t size = 0;
	u32 handle, perm;
	int rc, i;

	if (!dp || !dev->of_node)
		return -EOPNOTSUPP;
	for_each_sgtable_sg(sgt, sg, i)
		size += sg->length;
	if (!IS_ALIGNED(pa, BIT(DEVPERM_PAGE_SHIFT)) ||
	    !IS_ALIGNED(size, BIT(DEVPERM_PAGE_SHIFT)))
		return -EINVAL;

	mutex_lock(&dp->mutex);
	rc = devperm_session(optee);
	if (!rc)
		rc = devperm_get_device(optee, dev, &handle, &perm);
	if (rc)
		goto out;

	/* All the device may get: the buffer's direction is not known here */
	param[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT;
	param[0].u.value.a = handle;
	param[0].u.value.b = perm;
	param[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT;
	param[1].u.value.a = lower_32_bits(pa >> DEVPERM_PAGE_SHIFT);
	param[1].u.value.b = upper_32_bits(pa >> DEVPERM_PAGE_SHIFT);
	param[2].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT;
	param[2].u.value.a = size >> DEVPERM_PAGE_SHIFT;
	param[3].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT;
	rc = devperm_invoke(optee, PTA_DEVPERM_CMD_GRANT, param, 4);
	if (rc)
		goto out;
	*dev_addr = (dma_addr_t)param[3].u.value.a << DEVPERM_PAGE_SHIFT;
	*cookie = (u64)handle << 32 | param[3].u.value.b;
out:
	mutex_unlock(&dp->mutex);
	return rc;
}

int optee_devperm_revoke(struct optee *optee, struct device *dev, u64 cookie)
{
	struct optee_devperm *dp = optee->devperm;
	struct tee_param param = {
		.attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT,
		.u.value.a = upper_32_bits(cookie),
		.u.value.b = lower_32_bits(cookie),
	};
	int rc;

	/* The OP-TEE driver went away: the grant and the lend stay */
	if (!dp) {
		dev_err(dev, "protected buffer not revoked: no OP-TEE\n");
		return -ENODEV;
	}
	mutex_lock(&dp->mutex);
	rc = dp->open ? devperm_invoke(optee, PTA_DEVPERM_CMD_REVOKE, &param, 1) :
			-ENODEV;
	mutex_unlock(&dp->mutex);
	/* The secure world keeps the grant and the memory stays lent */
	if (rc)
		dev_err(dev, "protected buffer not revoked: %d\n", rc);
	return rc;
}

int optee_devperm_init(struct optee *optee)
{
	struct optee_devperm *dp = kzalloc(sizeof(*dp), GFP_KERNEL);

	if (!dp)
		return -ENOMEM;
	mutex_init(&dp->mutex);
	INIT_LIST_HEAD(&dp->devs);
	optee->devperm = dp;
	return 0;
}

/*
 * Closes the session while OP-TEE can still be called. Buffers may still
 * be attached: their grants fail and their revokes leak the buffer.
 */
void optee_devperm_uninit(struct optee *optee)
{
	struct optee_devperm *dp = optee->devperm;
	struct optee_devperm_dev *d, *tmp;

	if (!dp)
		return;
	mutex_lock(&dp->mutex);
	if (dp->open)
		tee_client_close_session(optee->ctx, dp->session);
	dp->open = false;
	dp->tried = true;
	list_for_each_entry_safe(d, tmp, &dp->devs, link) {
		of_node_put(d->np);
		kfree(d);
	}
	INIT_LIST_HEAD(&dp->devs);
	mutex_unlock(&dp->mutex);
}

/* Once the TEE device is unregistered: no buffer of its heaps is left */
void optee_devperm_free(struct optee *optee)
{
	struct optee_devperm *dp = optee->devperm;

	if (!dp)
		return;
	mutex_destroy(&dp->mutex);
	kfree(dp);
	optee->devperm = NULL;
}
