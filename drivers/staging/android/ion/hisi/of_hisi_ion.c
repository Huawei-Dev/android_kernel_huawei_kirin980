/* Copyright (c) Hisilicon Technologies Co., Ltd. 2001-2019. All rights reserved.
 * FileName: of_hisi_ion.c
 * Description: This program is free software; you can redistribute it
 * and/or modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation;
 * either version 2 of the License,
 * or (at your option) any later version.
 * Author:Chen Feng
 * Create:2014-05-15
 */

#define pr_fmt(fmt) "Ion: " fmt

#include <asm/cacheflush.h>
#include <asm/cputype.h>
#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/hisi/hisi_ion.h>
#include <linux/hisi/hisi_idle_sleep.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_fdt.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/sched/mm.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>

#include "ion.h"
#include "hisi_ion_priv.h"
#include "sec_alloc.h"

#define MAX_D_TABLE_NUM  5
#define MAX_HISI_ION_DYNAMIC_AREA_NAME_LEN  64
#define HISI_ION_FLUSH_ALL_CPUS_CACHES_THRESHOLD  0x1000000 /*16MB*/
#define MAX_WATER_MARK (SZ_1M * 220 / PAGE_SIZE) /* 220MB */

struct hisi_ion_dynamic_area {
	phys_addr_t    base;
	unsigned long  size;
	char           name[MAX_HISI_ION_DYNAMIC_AREA_NAME_LEN];
};

struct hisi_ion_type_table {
	const char *name;
	enum ion_heap_type type;
};

static const struct hisi_ion_type_table ion_type_table[] = {
	{"ion_system", ION_HEAP_TYPE_SYSTEM},
	{"ion_system_contig", ION_HEAP_TYPE_SYSTEM_CONTIG},
	{"ion_carveout", ION_HEAP_TYPE_CARVEOUT},
#ifdef CONFIG_ION_HISI_CPA
	{"ion_cpa", ION_HEAP_TYPE_CPA},
#endif
#ifdef CONFIG_ION_HISI_SECCM
	{"ion_sec", ION_HEAP_TYPE_SECCM},
#endif
#ifdef CONFIG_ION_HISI_SECSG
	{"ion_sec", ION_HEAP_TYPE_SEC_CONTIG},
	{"ion_sec_sg", ION_HEAP_TYPE_SECSG},
#endif
#ifdef CONFIG_ION_HISI_DMA_POOL
	{"ion_dma_pool", ION_HEAP_TYPE_DMA_POOL},
#endif
};

static int num_heaps;
struct platform_device *hisi_ion_pdev;
static struct hisi_ion_dynamic_area  d_table[MAX_D_TABLE_NUM];
static int ion_dynamic_area_count;

static int add_dynamic_area(phys_addr_t base,
				unsigned long  len,
				const char *name)
{
	int ret = 0;
	int i = ion_dynamic_area_count;

	if (i < MAX_D_TABLE_NUM) {
		d_table[i].base = base;
		d_table[i].size  = len;
		strncpy(d_table[i].name, name,/* unsafe_function_ignore: strncpy */
				MAX_HISI_ION_DYNAMIC_AREA_NAME_LEN-1);
		d_table[i].name[MAX_HISI_ION_DYNAMIC_AREA_NAME_LEN-1] = '\0';
		pr_err("insert heap-name %s\n", d_table[i].name);
		ion_dynamic_area_count++;
		return ret;
	}

	return -EFAULT;
}

static struct hisi_ion_dynamic_area *find_dynamic_area_by_name(const char *name)
{
	int i = 0;

	if (!name)
		return NULL;

	for (; i < MAX_D_TABLE_NUM; i++) {
		pr_err("name = %s, table name =%s\n", name, d_table[i].name);
		if (!strcmp(name, d_table[i].name))
			return &d_table[i];
	}

	return NULL;
}

static int  hisi_ion_reserve_area(struct reserved_mem *rmem)
{
	char *status = NULL;
	int  namesize = 0;
	const char *heapname = NULL;

	status = (char *)of_get_flat_dt_prop(rmem->fdt_node, "status", NULL);
	if (status && (strncmp(status, "ok", strlen("ok")) != 0))
		return 0;

	heapname = of_get_flat_dt_prop(rmem->fdt_node, "heap-name", &namesize);
	if (!heapname || (namesize <= 0)) {
		pr_err("no 'heap-name' property namesize=%d\n", namesize);
		return -EFAULT;
	}

	pr_info("base 0x%llx, size is 0x%llx, node name %s, heap-name %s namesize %d,[%d][%d][%d][%d]\n",
			rmem->base, rmem->size, rmem->name, heapname, namesize,
			 heapname[0], heapname[1], heapname[2], heapname[3]);

	if (add_dynamic_area(rmem->base, rmem->size, heapname)) {
		pr_err("fail to add to dynamic area\n");
		return -EFAULT;
	}

	return 0;
}
RESERVEDMEM_OF_DECLARE(hisi_ion, "hisi_ion", hisi_ion_reserve_area);

static int ion_secmem_heap_phys(struct ion_heap *heap,
				struct ion_buffer *buffer,
				phys_addr_t *addr, size_t *len)
{
	if (heap->type == ION_HEAP_TYPE_SECCM)
		return ion_seccm_heap_phys(heap, buffer, addr, len);
	else if (heap->type == ION_HEAP_TYPE_SEC_CONTIG)
		return ion_seccg_heap_phys(heap, buffer, addr, len);
	else if (heap->type == ION_HEAP_TYPE_SECSG)
		return ion_secsg_heap_phys(heap, buffer, addr, len);
	else if (heap->type == ION_HEAP_TYPE_CPA)
		return ion_cpa_heap_phys(heap, buffer, addr, len);
	else
		pr_err("not sec buffer\n");

	return -EINVAL;
}

int ion_secmem_get_phys(struct dma_buf *dmabuf,
		phys_addr_t *addr, size_t *len)
{
	struct ion_buffer *buffer = NULL;
	int ret;

	if (!dmabuf || !is_ion_dma_buf(dmabuf)) {
		pr_err("%s: dmabuf is not coherent with a ION buffer !\n",
			__func__);
		return -EINVAL;
	}

	if (!addr || !len) {
		pr_err("%s: invalid addr or len pointer\n", __func__);
		return -EINVAL;
	}

	buffer = dmabuf->priv;
	if (!buffer) {
		pr_err("%s: ION buffer pointer is NULL!\n", __func__);
		return -EINVAL;
	}

	ret = ion_secmem_heap_phys(buffer->heap, buffer, addr, len);

	return ret;
}

#ifdef CONFIG_ION_HISI_SECSG
static bool check_heap_type_secure(struct ion_heap *heap)
{
	switch(heap->type) {
	case ION_HEAP_TYPE_SECCM:
	case ION_HEAP_TYPE_SEC_CONTIG:
	case ION_HEAP_TYPE_SECSG:
	case ION_HEAP_TYPE_CPA:
		return true;
	default:
		return false;
	}
}

/**
 * secmem_get_buffer() - Map secure ION buffer's sharefd to buffid or sg_table
 * @fd: secure ION buffer's sharefd
 * @table: return table to caller when buffer is used by secure service.
 * @id: return buffid to caller when buffer is used by DRM service.
 * @type: return SEC_DRM_TEE when buffer is used by DRM, return SEC_SVC_MAX when
 *        buffer is used by secure service.
 *
 * When map success return 0, otherwise return errno.
 *
 * Attention: This function is only called by tzdriver, please do not use it
 * in other driver.
 */
int secmem_get_buffer(int fd, struct sg_table **table, u64 *id,
		      enum SEC_SVC *type)
{
	struct dma_buf *dmabuf = NULL;
	struct ion_buffer *buffer = NULL;
	struct ion_heap *heap = NULL;

	if (!table || !id || !type)
		return -EINVAL;

	dmabuf = dma_buf_get(fd);
	if (!dmabuf) {
		pr_err("%s: invalid fd!\n", __func__);
		return -EINVAL;
	}

	if (!is_ion_dma_buf(dmabuf)) {
		pr_err("%s: dmabuf is no a ION buffer !\n", __func__);
		goto err;
	}

	buffer = dmabuf->priv;
	if (!buffer) {
		pr_err("%s: dmabuf has no ION buffer!\n", __func__);
		goto err;
	}

	heap = buffer->heap;
	if (!heap) {
		pr_err("%s: invalid ION buffer's heap!\n", __func__);
		goto err;
	}

	if(!check_heap_type_secure(heap)) {
		pr_err("%s: ION heap is not secure heap!\n", __func__);
		goto err;
	}

	if (buffer->id) {
		*id = buffer->id;
		*type = SEC_DRM_TEE;
	} else {
		*table = buffer->sg_table;
		*type = SEC_SVC_MAX;
	}

	dma_buf_put(dmabuf);

	return 0;
 err:
	dma_buf_put(dmabuf);
	return -EINVAL;
}
#endif

/* return platform device */
struct platform_device *get_hisi_ion_platform_device(void)
{
	return hisi_ion_pdev;
}

static inline void artemis_flush_cache(unsigned int level)
{
	asm volatile("msr s1_1_c15_c14_0, %0" : : "r" (level));
	asm volatile("dsb sy");
	asm volatile("isb");
}

static inline void artemis_flush_cache_all(void)
{
	artemis_flush_cache(0); /*flush L1 cache*/

	artemis_flush_cache(2); /*flush l2 cache*/
}

static void hisi_ion_flush_cache_all(void *dummy)
{
	unsigned int midr = read_cpuid_id();

	if (MIDR_PARTNUM(midr) == ARM_CPU_PART_CORTEX_A73)
		artemis_flush_cache_all();
	else
		flush_cache_all();
}
void ion_flush_all_cpus_caches(void)
{
	int cpu;
	cpumask_t mask;
	unsigned int idle_cpus;

	cpumask_clear(&mask);

	preempt_disable();

	idle_cpus = hisi_get_idle_cpumask();
	for_each_online_cpu(cpu) { /*lint !e574 */
		if ((idle_cpus & BIT(cpu)) == 0)
			cpumask_set_cpu(cpu, &mask);
	}

	if ((idle_cpus & 0x0f) == 0x0f)
		cpumask_set_cpu(0, &mask);

	if ((idle_cpus & 0xf0) == 0xf0)
		cpumask_set_cpu(4, &mask);

	on_each_cpu_mask(&mask, hisi_ion_flush_cache_all, NULL, 1);

	preempt_enable();
}


/* Resolve a userspace range to an offset in the DMA-BUF held by the caller.
 * The caller holds mm->mmap_sem for reading.
 */
static int check_vaddr_bounds(struct mm_struct *mm, struct dma_buf *buf,
	unsigned long start, unsigned long length, unsigned long *buf_offset)
{
	struct vm_area_struct *vma;
	unsigned long map_offset, delta;

	if (start >= start + length ||
	    !access_ok(VERIFY_WRITE, start, length) ||
	    !PAGE_ALIGNED(start) || !PAGE_ALIGNED(length))
		return -EINVAL;

	vma = find_vma(mm, start);
	if (!vma || start < vma->vm_start || start + length > vma->vm_end)
		return -EINVAL;

	/* ION shared mappings retain the DMA-BUF file and page offset. */
	if (vma->vm_file != buf->file || !(vma->vm_flags & VM_SHARED))
		return -EINVAL;

	if (vma->vm_pgoff > (buf->size >> PAGE_SHIFT))
		return -EINVAL;

	map_offset = vma->vm_pgoff << PAGE_SHIFT;
	delta = start - vma->vm_start;
	if (delta > buf->size - map_offset)
		return -EINVAL;

	map_offset += delta;
	if (length > buf->size - map_offset)
		return -EINVAL;

	*buf_offset = map_offset;
	return 0;
}

static int ion_do_cache_op(struct dma_buf *buf, unsigned long offset,
	unsigned long length, unsigned int cmd)
{
	struct ion_buffer *buffer = buf->priv;
	void *base;
	void *kaddr;

	/* Do not establish CPU mappings of protected ION allocations. */
	if (buffer->flags & ION_FLAG_SECURE_BUFFER)
		return -EPERM;

	if (!ION_IS_CACHED(buffer->flags))
		return 0;

	/* Retain the original large-range optimization after validation. */
	if (length >= HISI_ION_FLUSH_ALL_CPUS_CACHES_THRESHOLD) {
		ion_flush_all_cpus_caches();
		return 0;
	}

	/* The ION map callback maps the entire allocation and takes a
	 * reference on its kernel mapping. No user VA or PAN override is
	 * required for cache maintenance.
	 */
	base = dma_buf_kmap(buf, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);
	if (!base)
		return -ENOMEM;

	kaddr = (char *)base + offset;
	if (cmd == ION_HISI_CLEAN_CACHES)
		__dma_map_area(kaddr, length, DMA_BIDIRECTIONAL);
	else
		__dma_unmap_area(kaddr, length, DMA_FROM_DEVICE);

	dma_buf_kunmap(buf, 0, base);
	return 0;
}

int hisi_ion_cache_operate(int fd, unsigned long uaddr,
	unsigned long offset, unsigned long length, unsigned int cmd)
{
	struct dma_buf *buf;
	struct mm_struct *mm;
	unsigned long start, buf_offset;
	int ret;

	if (cmd != ION_HISI_CLEAN_CACHES && cmd != ION_HISI_INV_CACHES)
		return -EINVAL;

	start = uaddr + offset;
	if (uaddr > start)
		return -EINVAL;

	buf = dma_buf_get(fd);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	if (!is_ion_dma_buf(buf)) {
		ret = -EINVAL;
		goto out_put;
	}

	mm = get_task_mm(current);
	if (!mm) {
		ret = -EINVAL;
		goto out_put;
	}

	down_read(&mm->mmap_sem);
	ret = check_vaddr_bounds(mm, buf, start, length, &buf_offset);
	up_read(&mm->mmap_sem);
	mmput(mm);
	if (ret) {
		pr_err_ratelimited("%s: invalid ION range fd=%d len=%lu\n",
			__func__, fd, length);
		goto out_put;
	}

	/* The DMA-BUF reference keeps the backing pages alive even if the
	 * userspace mapping is subsequently removed.
	 */
	ret = ion_do_cache_op(buf, buf_offset, length, cmd);
	if (ret)
		pr_err_ratelimited("%s: cache sync failed fd=%d ret=%d\n",
			__func__, fd, ret);

out_put:
	dma_buf_put(buf);
	return ret;
}

static int get_type_by_name(const char *name, enum ion_heap_type *type)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ion_type_table); i++) {
		if (strcmp(name, ion_type_table[i].name))
			continue;
		*type = ion_type_table[i].type;
		return 0;
	}
	return -EINVAL;
}

static char *get_data_from_phandle_node(struct device_node *phandle_node,
			const char *status, struct device_node *np)
{
	int len, ret;
	struct property *prop = NULL;

	ret = of_property_read_string(phandle_node,
			"status", &status);
	if (!ret) {
		if (strncmp("ok", status, strlen("ok")))
			return NULL;
	}

	prop = of_find_property(phandle_node, "heap-name",
							&len);
	if (!prop) {
		pr_err("no heap-name in phandle of node %s\n",
		np->name);
		return NULL;
	}

	if (!prop->value || !prop->length) {
		pr_err("%s %s %d, node %s, invalid phandle, value=%pK,length=%d\n",
				 __FILE__, __func__, __LINE__,
				 np->name, prop->value,
				 prop->length);
		return NULL;
	}

	return prop->value;
}

static int get_property_need(const char *heap_name, struct device_node *np,
					struct platform_device *pdev, struct ion_platform_heap *p_data)
{
	int ret;
	unsigned int base = 0;
	unsigned int size = 0;
	unsigned int id = 0;
	const char *type_name = NULL;
	enum ion_heap_type type = 0;

	ret = of_property_read_u32(np, "heap-id", &id);
	if (ret < 0) {
		pr_err("check the id %s\n", np->name);
		return -1;
	}

	ret = of_property_read_u32(np, "heap-base", &base);
	if (ret < 0) {
		pr_err("check the base of node %s\n", np->name);
		return -1;
	}

	ret = of_property_read_u32(np, "heap-size", &size);
	if (ret < 0) {
		pr_err("check the size of node %s\n", np->name);
		return -1;
	}

	ret = of_property_read_string(np, "heap-type", &type_name);
	if (ret < 0) {
		pr_err("check the type of node %s\n", np->name);
		return -1;
	}
	ret = get_type_by_name(type_name, &type);
	if (ret < 0) {
		pr_err("type name error %s!\n", type_name);
		return -1;
	}

	p_data->name = heap_name;
	p_data->base = base;
	p_data->size = size;
	p_data->id = id;
	p_data->type = type;
	p_data->priv = (void *)&pdev->dev;
	return 0;
}

static void set_platform_heaps_value(struct ion_platform_heap *p_data,
										int index)
{
	if (!p_data->base && !p_data->size) {
		struct hisi_ion_dynamic_area *area = NULL;

		pr_err("[%d] heap [%s] base =0, try to find dynamic area\n",
			index, p_data->name);
		area = find_dynamic_area_by_name(p_data->name);
		if (area) {
			p_data->base = area->base;
			p_data->size = area->size;
			pr_err("have found heap name %s base = %lx, size %zu\n",
				 p_data->name,
				 (unsigned long)p_data->base,
				 p_data->size);
		}
	}
}

static int hisi_set_platform_data(struct platform_device *pdev,
	const struct  device_node *dt_node,
	struct ion_platform_heap **platform_heaps)
{
	const char *heap_name = NULL;
	const char *status = NULL;
	int ret = 0;
	struct device_node *np = NULL;
	struct device_node *phandle_node = NULL;
	struct ion_platform_heap *p_data = NULL;
	int index = 0;

	pr_err("[node--           node_name--           heap_name--id--type-      base       --       size       .\n");
	for_each_child_of_node(dt_node, np) {
		ret = of_property_read_string(np, "status", &status);
		if (!ret) {
			if (strncmp("ok", status, strlen("ok")))
				continue;
		}

		phandle_node = of_parse_phandle(np, "heap-name", 0);
		if (phandle_node) {
			heap_name = get_data_from_phandle_node(phandle_node, status, np);
			if(!heap_name)
				continue;
		} else {
			ret = of_property_read_string(np, "heap-name",
					&heap_name);
			if (ret < 0) {
				pr_err("invalid heap-name in node [%s].\n",
					np->name);
				continue;
			}
		}
		p_data = devm_kzalloc(&pdev->dev,
					sizeof(struct ion_platform_heap),
					GFP_KERNEL);
		if (!p_data)
			return -ENOMEM;

		ret = get_property_need(heap_name, np, pdev, p_data);
		if (ret) {
			devm_kfree(&pdev->dev, p_data);
			continue;
		}

		set_platform_heaps_value(p_data, index);
		platform_heaps[index] = p_data;
		pr_err("%2d:%20s--%20s--%2d--%2d--[%16lx]--[%16lx]\n",
			index, np->name, heap_name, p_data->id, p_data->type,
			(unsigned long)platform_heaps[index]->base,
			platform_heaps[index]->size);
		index++;
	}
	num_heaps = index;
	return 0;
}

static struct ion_heap *ion_heap_create(struct ion_platform_heap *heap_data)
{
	struct ion_heap *heap = NULL;

	if (heap_data == NULL) {
		pr_err("\t\t%s: Invalid heap \n", __func__);
		return ERR_PTR(-EINVAL);
	}

	switch (heap_data->type) {
	case ION_HEAP_TYPE_SYSTEM:
		heap = ion_system_heap_create(heap_data);
		break;

	case ION_HEAP_TYPE_CARVEOUT:
		heap = ion_carveout_heap_create(heap_data);
		break;

	case ION_HEAP_TYPE_SECCM:
		heap = ion_seccm_heap_create(heap_data);
		break;

	case ION_HEAP_TYPE_SEC_CONTIG:
		heap = ion_seccg_heap_create(heap_data);
		break;

	case ION_HEAP_TYPE_SECSG:
		heap = ion_secsg_heap_create(heap_data);
		break;
#ifdef CONFIG_ION_HISI_CPA
	case ION_HEAP_TYPE_CPA:
		heap = ion_cpa_heap_create(heap_data);
		break;
#endif
	case ION_HEAP_TYPE_DMA_POOL:
		heap = ion_dma_pool_heap_create(heap_data);
		break;
	default:
		pr_err("\t\t%s: Invalid heap type %d\n", __func__,
		       heap_data->type);
		return ERR_PTR(-EINVAL);
	}

	if (IS_ERR_OR_NULL(heap)) {
		pr_err("%s: error creating heap %s type %d base %lx size %lx\n",
				__func__,
				heap_data->name,
				heap_data->type,
				(unsigned long)heap_data->base,
				(unsigned long)heap_data->size);
		return ERR_PTR(-EINVAL);
	}

	heap->name = heap_data->name; /* [false alarm]:The heap point have returned err in 532~539 if it's null */
	heap->id = heap_data->id;
	return heap;
}

static ssize_t sys_pool_watermark_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t size)
{
	unsigned long val;
	int ret;

	ret = kstrtoul(buf, 0, &val);
	if (ret)
		return ret;

	if (!val || val > MAX_WATER_MARK)
		return -EINVAL;

	set_sys_pool_watermark(val);

	return size;
}
static DEVICE_ATTR_WO(sys_pool_watermark);

static struct attribute *sys_pool_attrs[] = {
	&dev_attr_sys_pool_watermark.attr,
	NULL,
};

static const struct attribute_group sys_pool_attr_group = {
	.name = NULL,
	.attrs = sys_pool_attrs,
};

static int hisi_ion_probe(struct platform_device *pdev)
{
	int index;
	int err;
	static struct ion_platform_heap **pheaps;
	struct device_node *np = NULL;
	const struct device_node *dt_node = pdev->dev.of_node;
	struct ion_heap *new_ion_heap = NULL;

	dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64)); /*lint !e598 !e648*/
	hisi_ion_pdev = pdev;
	pr_info("%s set dma_mask to 64bit , dma_mask =%lx\n", __func__,
			 (unsigned long)*hisi_ion_pdev->dev.dma_mask);

	/* Get heap node from pdev; */
	for_each_child_of_node(dt_node, np)
		num_heaps++;

	/* allocate ion_platform_heap buffers; */
	pheaps = devm_kzalloc(&pdev->dev,
				 sizeof(struct ion_platform_heap *) *
				 num_heaps,
				 GFP_KERNEL);
	if (!pheaps)
		return -ENOMEM;

	/* Get and set heap info to ion_pheaps; */
	err = hisi_set_platform_data(pdev, dt_node, pheaps);
	if (err) {
		devm_kfree(&pdev->dev, pheaps);
		pr_err("ion set platform data error!\n");
		return err;
	}
	pr_err("get platform heap info done!\n");
	/* Scan hisi heaps to ION; */
	for (index = 0; index < num_heaps; index++) {
		new_ion_heap = ion_heap_create(pheaps[index]);
		if (IS_ERR_OR_NULL(new_ion_heap)) {
			pr_err("[%2d]err create[%20s]--[id:%d]--[type:%d]--[base:%lx @ size:%lx]\n",
					index,
					pheaps[index]->name,
					pheaps[index]->id,
					pheaps[index]->type,
					(unsigned long)pheaps[index]->base,
					(unsigned long)pheaps[index]->size);
			continue;
		}
		pr_info("[%2d] Create [%20s]--[id:%d]--[type:%d]--[base:%lx @ size:%lx]\n",
		 index,
		 pheaps[index]->name,
		 pheaps[index]->id,
		 pheaps[index]->type,
		 (unsigned long)pheaps[index]->base,
		 (unsigned long)pheaps[index]->size);

		ion_device_add_heap(new_ion_heap);

		pr_info("[%2d] Add    [%20s]--[id:%d]--[type:%d]--[base:%lx @ size:%lx]\n",
		 index,
		 new_ion_heap->name,
		 new_ion_heap->id,
		 new_ion_heap->type,
		 (unsigned long)pheaps[index]->base,
		 (unsigned long)pheaps[index]->size);
	}

	sec_alloc_init(pdev);

	err = sysfs_create_group(&pdev->dev.kobj, &sys_pool_attr_group);
	if (err)
		pr_err("create sys_pool attr fail!\n");

	return 0;
}

static const struct of_device_id hisi_ion_match_table[] = {
	{.compatible = "hisilicon,hisi-ion"},
	{},
};

static struct platform_driver hisi_ion_driver = {
	.probe = hisi_ion_probe,
	.driver = {
		.name = "ion-hisi",
		.of_match_table = hisi_ion_match_table,
	},
};

static int __init hisi_ion_init(void)
{
	int ret;

	ret = platform_driver_register(&hisi_ion_driver);

	return ret;
}

subsys_initcall(hisi_ion_init);

