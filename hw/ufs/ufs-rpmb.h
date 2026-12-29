/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_UFS_RPMB_H
#define HW_UFS_RPMB_H

#include "ufs.h"

#define UFS_RPMB_MAX_FRAMES 64

bool ufs_rpmb_realize(UfsHc *u, Error **errp);
void ufs_rpmb_reset(UfsHc *u);
void ufs_rpmb_unit_desc(UfsHc *u, RpmbUnitDescriptor *desc);
UfsReqResult ufs_rpmb_scsi(UfsRequest *req);

#endif
