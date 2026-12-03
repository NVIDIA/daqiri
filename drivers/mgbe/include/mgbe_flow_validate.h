/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 */
#ifndef MGBE_FLOW_VALIDATE_H
#define MGBE_FLOW_VALIDATE_H
#include "mgbe_pmd_uapi.h"
/* Shared by the kernel and hardware-free adversarial-input tests. */
static inline int mgbe_pmd_valid_flow_program(const struct mgbe_pmd_flow_program* p,
                                              unsigned int queues, unsigned int entries,
                                              unsigned int bytes) {
  unsigned int i;
  if (p->abi != MGBE_PMD_ABI || !queues || queues > MGBE_PMD_MAX_QUEUES || !p->count ||
      p->count > entries || p->count > MGBE_PMD_MAX_FLOW_ENTRIES || bytes < 4)
    return 0;
  for (i = 0; i < p->count; ++i) {
    const struct mgbe_pmd_flow_entry* e = &p->entries[i];
    if ((e->offset & 3) || (unsigned int)e->offset + 4 > bytes || (e->value & ~e->mask)) return 0;
    if (e->flags == MGBE_PMD_FLOW_ROUTE) {
      if (e->channel >= queues || e->next) return 0;
    } else if (e->flags || e->channel || !e->mask || e->next <= i + 1 || e->next >= p->count) {
      return 0;
    }
  }
  return p->entries[p->count - 1].flags == MGBE_PMD_FLOW_ROUTE && !p->entries[p->count - 1].mask;
}
#endif
