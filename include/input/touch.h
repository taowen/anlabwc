/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_TOUCH_H
#define LABWC_TOUCH_H

#include "labwc.h"

void touch_init(struct seat *seat);
void touch_finish(struct seat *seat);
void touch_begin_interactive(struct view *view, int32_t id,
	enum input_mode mode, enum lab_edge edges);

#endif /* LABWC_TOUCH_H */
