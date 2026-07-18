/* src/lb.h */
#pragma once

#include "config.h"

backend *lb_select_backend(service_config *svc);
