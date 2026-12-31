#ifndef DATASYSTEM_TRANSFER_ENGINE_CORE_ROUTE_H
#define DATASYSTEM_TRANSFER_ENGINE_CORE_ROUTE_H

#include <cstddef>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "datasystem/status.h"
#include "datasystem/transfer_engine.h"
#include "datasystem/transfer_engine/transport/transport.h"

namespace datasystem::v2 {

/**
 * @brief Build the preference order once per scenario at initialization.
 * @param[in] enabled Names of successfully started memory transports.
 * @param[in] sameHost Whether both ends are on the same host.
 * @param[in] ascendHbm Whether either end uses Ascend HBM.
 * @return Enabled names in lookup order.
 */
std::vector<std::string> MemoryOrder(std::set<std::string> enabled, bool sameHost, bool ascendHbm);

/**
 * @brief Select a backend for one validated memory operation.
 * @param[in] batchId Valid execution batch owned by this engine.
 * @param[in] id Original request index with validated ranges and permissions.
 * @param[in] ordered Eligible backends in the fixed order for this scenario.
 * @param[out] selected Index into ordered on success, ordered.size() on failure.
 * @return K_OK on selection, or the reason no backend was selected.
 */
Status SelectRoute(const BatchID &batchId, RequestID id,
                   const std::vector<std::reference_wrapper<Transport>> &ordered,
                   size_t &selected);

}  // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_CORE_ROUTE_H
