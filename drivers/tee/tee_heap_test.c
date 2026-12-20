// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the grant path of the TEE protected memory heap,
 * included by tee_heap.c to reach its static helpers.
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/gfp.h>

struct fake_pool {
	struct tee_protmem_pool pool;
	int grant_ret;
	int revoke_ret;
	int grants;
	int revokes;
	int frees;
	struct device *dev;
	struct sg_table *sgt;
	u64 revoked_cookie;
};

#define FAKE_DEV_ADDR	0x80000000ULL
#define FAKE_COOKIE	0x1234ULL

static struct fake_pool *to_fake(struct tee_protmem_pool *pool)
{
	return container_of(pool, struct fake_pool, pool);
}

static int fake_grant(struct tee_protmem_pool *pool, struct device *dev,
		      struct sg_table *sgt, dma_addr_t *dev_addr, u64 *cookie)
{
	struct fake_pool *fp = to_fake(pool);

	fp->grants++;
	fp->dev = dev;
	fp->sgt = sgt;
	if (fp->grant_ret)
		return fp->grant_ret;
	*dev_addr = FAKE_DEV_ADDR;
	*cookie = FAKE_COOKIE;
	return 0;
}

static int fake_revoke(struct tee_protmem_pool *pool, struct device *dev,
		       u64 cookie)
{
	struct fake_pool *fp = to_fake(pool);

	fp->revokes++;
	fp->revoked_cookie = cookie;
	return fp->revoke_ret;
}

static void fake_free(struct tee_protmem_pool *pool, struct sg_table *sgt)
{
	to_fake(pool)->frees++;
	sg_free_table(sgt);
}

static const struct tee_protmem_pool_ops fake_grant_ops = {
	.free = fake_free,
	.grant = fake_grant,
	.revoke = fake_revoke,
};

static const struct tee_protmem_pool_ops fake_plain_ops = {};

struct heap_test_ctx {
	struct fake_pool fp;
	struct tee_dma_heap heap;
	struct tee_heap_buffer buf;
	struct dma_buf dmabuf;
	struct dma_buf_attachment att;
	struct page *pages;
	bool attached;
};

static int heap_attach(struct heap_test_ctx *c)
{
	int ret = tee_heap_attach(&c->dmabuf, &c->att);

	c->attached = !ret;
	return ret;
}

static void heap_detach(struct heap_test_ctx *c)
{
	tee_heap_detach(&c->dmabuf, &c->att);
	c->attached = false;
}

/* Release the dma-buf while the heap still has another user */
static void heap_buf_free(struct kunit *test, struct heap_test_ctx *c)
{
	struct tee_heap_buffer *buf;

	buf = kmemdup(&c->buf, sizeof(*buf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	memset(&c->buf.table, 0, sizeof(c->buf.table));
	mutex_init(&c->heap.mu);
	kref_init(&c->heap.kref);
	kref_get(&c->heap.kref);
	c->dmabuf.priv = buf;
	tee_heap_buf_free(&c->dmabuf);
	c->dmabuf.priv = &c->buf;
	KUNIT_EXPECT_EQ(test, kref_read(&c->heap.kref), 1);
}

static void heap_test_exit(struct kunit *test)
{
	struct heap_test_ctx *c = test->priv;

	if (!c)
		return;
	if (c->attached)
		tee_heap_detach(&c->dmabuf, &c->att);
	sg_free_table(&c->buf.table);
	if (c->pages)
		__free_pages(c->pages, 2);
}

static bool fake_dev_protected(struct device *dev)
{
	return true;
}

/*
 * A buffer of two pages, adjacent or not, attached by a kunit device whose
 * stream the secure world owns when @marked.
 */
static struct heap_test_ctx *heap_test_setup(struct kunit *test,
					     const struct tee_protmem_pool_ops *ops,
					     bool marked, bool contiguous)
{
	struct heap_test_ctx *c;
	struct scatterlist *sg;
	struct device *dev;

	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	test->priv = c;
	c->pages = alloc_pages(GFP_KERNEL, 2);
	KUNIT_ASSERT_NOT_NULL(test, c->pages);
	KUNIT_ASSERT_EQ(test, sg_alloc_table(&c->buf.table, 2, GFP_KERNEL), 0);

	sg = c->buf.table.sgl;
	sg_set_page(sg, c->pages, PAGE_SIZE, 0);
	sg_set_page(sg_next(sg), contiguous ? c->pages + 1 : c->pages + 3,
		    PAGE_SIZE, 0);

	c->fp.pool.ops = ops;
	c->heap.pool = &c->fp.pool;
	c->buf.heap = &c->heap;
	c->buf.size = 2 * PAGE_SIZE;
	c->dmabuf.priv = &c->buf;
	c->dmabuf.ops = &tee_heap_buf_ops;

	dev = kunit_device_register(test, "tee-heap-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	if (marked)
		kunit_activate_static_stub(test, tee_heap_dev_protected,
					   fake_dev_protected);
	c->att.dev = dev;
	c->att.dmabuf = &c->dmabuf;
	return c;
}

static void grant_map_revoke_test(struct kunit *test)
{
	struct heap_test_ctx *c;
	struct sg_table *sgt;
	struct tee_heap_attachment *a;

	c = heap_test_setup(test, &fake_grant_ops, true, true);
	KUNIT_ASSERT_EQ(test, heap_attach(c), 0);
	a = c->att.priv;
	KUNIT_EXPECT_EQ(test, c->fp.grants, 1);
	KUNIT_EXPECT_PTR_EQ(test, c->fp.dev, c->att.dev);
	KUNIT_EXPECT_PTR_EQ(test, c->fp.sgt, &a->table);
	KUNIT_EXPECT_TRUE(test, a->granted);
	KUNIT_EXPECT_EQ(test, a->size, 2 * PAGE_SIZE);

	sgt = tee_heap_map_dma_buf(&c->att, DMA_BIDIRECTIONAL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(sgt));
	KUNIT_EXPECT_EQ(test, sgt->nents, 1);
	KUNIT_EXPECT_EQ(test, sg_dma_address(sgt->sgl), FAKE_DEV_ADDR);
	KUNIT_EXPECT_EQ(test, sg_dma_len(sgt->sgl), 2 * PAGE_SIZE);
	tee_heap_unmap_dma_buf(&c->att, sgt, DMA_BIDIRECTIONAL);
	KUNIT_EXPECT_EQ(test, c->fp.revokes, 0);

	heap_detach(c);
	KUNIT_EXPECT_EQ(test, c->fp.revokes, 1);
	KUNIT_EXPECT_EQ(test, c->fp.revoked_cookie, FAKE_COOKIE);
	KUNIT_EXPECT_FALSE(test, c->buf.revoke_failed);

	heap_buf_free(test, c);
	KUNIT_EXPECT_EQ(test, c->fp.frees, 1);
}

/* A buffer the device may still reach never goes back to the pool */
static void revoke_failed_test(struct kunit *test)
{
	struct heap_test_ctx *c;

	c = heap_test_setup(test, &fake_grant_ops, true, true);
	c->fp.revoke_ret = -EIO;
	KUNIT_ASSERT_EQ(test, heap_attach(c), 0);
	heap_detach(c);
	KUNIT_EXPECT_EQ(test, c->fp.revokes, 1);
	KUNIT_EXPECT_TRUE(test, c->buf.revoke_failed);

	heap_buf_free(test, c);
	KUNIT_EXPECT_EQ(test, c->fp.frees, 0);
}

static void grant_refused_test(struct kunit *test)
{
	struct heap_test_ctx *c;

	c = heap_test_setup(test, &fake_grant_ops, true, true);
	c->fp.grant_ret = -EACCES;
	KUNIT_EXPECT_EQ(test, heap_attach(c), -EACCES);
	KUNIT_EXPECT_EQ(test, c->fp.grants, 1);
	KUNIT_EXPECT_EQ(test, c->fp.revokes, 0);
}

static void grant_not_contiguous_test(struct kunit *test)
{
	struct heap_test_ctx *c;

	c = heap_test_setup(test, &fake_grant_ops, true, false);
	KUNIT_EXPECT_EQ(test, heap_attach(c), -EINVAL);
	KUNIT_EXPECT_EQ(test, c->fp.grants, 0);
}

static void marked_pool_cannot_grant_test(struct kunit *test)
{
	struct heap_test_ctx *c;

	c = heap_test_setup(test, &fake_plain_ops, true, true);
	KUNIT_EXPECT_EQ(test, heap_attach(c), -ENODEV);
}

static void unmarked_no_grant_test(struct kunit *test)
{
	struct heap_test_ctx *c;
	struct tee_heap_attachment *a;

	c = heap_test_setup(test, &fake_grant_ops, false, true);
	KUNIT_ASSERT_EQ(test, heap_attach(c), 0);
	a = c->att.priv;
	KUNIT_EXPECT_EQ(test, c->fp.grants, 0);
	KUNIT_EXPECT_FALSE(test, a->granted);
	heap_detach(c);
	KUNIT_EXPECT_EQ(test, c->fp.revokes, 0);
}

/* A device gets memory of a granting pool only by a grant */
static void unmarked_refused_test(struct kunit *test)
{
	struct heap_test_ctx *c;
	struct sg_table *sgt;

	c = heap_test_setup(test, &fake_grant_ops, false, true);
	KUNIT_ASSERT_EQ(test, heap_attach(c), 0);
	sgt = tee_heap_map_dma_buf(&c->att, DMA_BIDIRECTIONAL);
	KUNIT_EXPECT_PTR_EQ(test, sgt, ERR_PTR(-EPERM));
	heap_detach(c);
}

static struct kunit_case tee_heap_grant_cases[] = {
	KUNIT_CASE(grant_map_revoke_test),
	KUNIT_CASE(revoke_failed_test),
	KUNIT_CASE(grant_refused_test),
	KUNIT_CASE(grant_not_contiguous_test),
	KUNIT_CASE(marked_pool_cannot_grant_test),
	KUNIT_CASE(unmarked_no_grant_test),
	KUNIT_CASE(unmarked_refused_test),
	{}
};

static struct kunit_suite tee_heap_grant_suite = {
	.name = "tee-heap-grant",
	.exit = heap_test_exit,
	.test_cases = tee_heap_grant_cases,
};

kunit_test_suite(tee_heap_grant_suite);
