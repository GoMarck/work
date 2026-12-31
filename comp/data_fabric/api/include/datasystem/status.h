#ifndef DATASYSTEM_STATUS_H
#define DATASYSTEM_STATUS_H

#include "datasystem/utils/status.h"

// Use the same Status and StatusCode in the host and the standalone build.
namespace datasystem::v2 {
using ::datasystem::Status;
using ::datasystem::StatusCode;
}  // namespace datasystem::v2

#endif  // DATASYSTEM_STATUS_H
