/*
 * ARM SMMU explicit stream support
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_SMMU_STREAM_H
#define HW_ARM_SMMU_STREAM_H

#include "hw/arm/smmu-common.h"
#include "qapi/error.h"

typedef struct SMMUDevice SMMUStream;

SMMUStream *arm_smmu_register_stream(SMMUState *s, Object *owner,
                                     uint32_t sid, const char *name,
                                     Error **errp);
void arm_smmu_unregister_stream(SMMUStream *stream);
AddressSpace *arm_smmu_stream_address_space(SMMUStream *stream);
SMMUStreamFault arm_smmu_stream_last_fault(SMMUStream *stream,
                                           uint64_t *iova);
SMMUStream *arm_smmu_find_stream(SMMUState *s, uint32_t sid);

#endif /* HW_ARM_SMMU_STREAM_H */
