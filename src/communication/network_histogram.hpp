/*
 *
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 */

/*
 * network_histogram.hpp - Add instrumentations to the client side to get histogram of network requests
 */

#ifndef _NETWORK_HISTOGRAM_HPP_
#define _NETWORK_HISTOGRAM_HPP_


#include <atomic>
#include <array>

#include "network.h"


/* common histogram API (CS/SA) */
extern bool histo_is_collecting (void);
extern bool histo_is_supported (void);
extern int histo_start (bool for_all_trans);
extern int histo_stop (void);
extern int histo_print (FILE *stream);
extern int histo_print_global_stats (FILE *stream, bool cumulative, const char *substr);
extern void histo_clear (void);

extern void histo_add_request (int request, int sent);
extern void histo_finish_request (int request, int received);

#endif /* _NETWORK_HISTOGRAM_HPP_ */
