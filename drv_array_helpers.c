/*
 * Copyright 2017 The Chromium OS Authors. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
#include "drv_array_helpers.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

struct drv_array {
	void **items;
	uint32_t size;
	uint32_t item_size;
	uint32_t allocations;
};

struct drv_array *drv_array_init(uint32_t item_size)
{
	struct drv_array *array;

	array = calloc(1, sizeof(*array));
	if (!array)
		return NULL;

	/* Start with a power of 2 number of allocations. */
	array->allocations = 2;
	array->items = calloc(array->allocations, sizeof(*array->items));
	if (!array->items) {
		free(array);
		return NULL;
	}

	array->item_size = item_size;
	return array;
}

void *drv_array_append(struct drv_array *array, void *data)
{
	void *item;

	if (array->size >= array->allocations) {
		if (array->allocations > UINT32_MAX / 2 ||
		    array->allocations > SIZE_MAX / sizeof(*array->items) / 2)
			return NULL;
		void **new_items = realloc(array->items,
					   2 * array->allocations * sizeof(*array->items));
		if (!new_items)
			return NULL;
		array->items = new_items;
		array->allocations *= 2;
	}

	item = calloc(1, array->item_size);
	if (!item)
		return NULL;
	memcpy(item, data, array->item_size);
	array->items[array->size] = item;
	array->size++;
	return item;
}

void drv_array_remove(struct drv_array *array, uint32_t idx)
{
	uint32_t i;

	assert(array);
	assert(idx < array->size);

	free(array->items[idx]);
	array->items[idx] = NULL;

	for (i = idx + 1; i < array->size; i++)
		array->items[i - 1] = array->items[i];

	array->size--;
	if ((DIV_ROUND_UP(array->allocations, 2) > array->size) && array->allocations > 2) {
		void **items = realloc(array->items, array->allocations / 2 * sizeof(*items));
		if (items) {
			array->items = items;
			array->allocations /= 2;
		}
	}
}

void *drv_array_at_idx(struct drv_array *array, uint32_t idx)
{
	assert(idx < array->size);
	return array->items[idx];
}

uint32_t drv_array_size(struct drv_array *array)
{
	return array->size;
}

void drv_array_destroy(struct drv_array *array)
{
	uint32_t i;

	for (i = 0; i < array->size; i++)
		free(array->items[i]);

	free(array->items);
	free(array);
}
