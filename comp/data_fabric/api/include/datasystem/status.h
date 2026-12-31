#ifndef DATASYSTEM_STATUS_H
#define DATASYSTEM_STATUS_H

#include "datasystem/utils/status.h"

namespace datasystem::v2 {

/** @brief Reuse the host status type in both integrated and standalone builds. */
using ::datasystem::Status;

/** @brief Report the same status codes through every v2 entry point. */
using ::datasystem::StatusCode;

}  // namespace datasystem::v2

#endif  // DATASYSTEM_STATUS_H
