// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <sys/ucontext.h>

namespace idroid::isa_compat {

void init();
bool emulate(ucontext_t* uc);

}  // namespace idroid::isa_compat
