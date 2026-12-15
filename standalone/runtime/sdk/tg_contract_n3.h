/* RAM-only paths for the N3 bundle. Keep the standalone contract generated.
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TG_CONTRACT_N3_H
#define TG_CONTRACT_N3_H
#include "tg_contract.h"
#undef TG_PATH_CURRENT
#undef TG_PATH_LOG
#undef TG_PATH_RUN
#undef TG_FILE_UI_FONTS
#define TG_PATH_CURRENT "/tmp/raven"
#define TG_PATH_LOG "/tmp/raven/run"
#define TG_PATH_RUN "/tmp/raven/run"
#define TG_FILE_UI_FONTS "assets/fonts"
#define TG_FILE_N3_READY "display/ready"
#endif
