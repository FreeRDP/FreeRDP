/**
 * WinPR: Windows Portable Runtime
 * Counter ticks to nanoseconds
 *
 * Copyright 2026 Cong Zhang <congzhangzh@gmail.com>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef WINPR_LIB_SYSINFO_TICKS_H
#define WINPR_LIB_SYSINFO_TICKS_H

#include <winpr/wtypes.h>

/** count ticks of a counter with hz ticks per second, in nanoseconds. Whole seconds and the
 *  remainder apart: count * 10^9 passes 2^64 after 1845 s at 10 MHz. */
static inline UINT64 winpr_ticks_to_ns(UINT64 count, UINT64 hz)
{
	return (count / hz) * 1000000000ull + (count % hz) * 1000000000ull / hz;
}

#endif /* WINPR_LIB_SYSINFO_TICKS_H */
