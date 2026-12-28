#include "lemon/server/route_registry.h"

namespace lemon {

std::unique_ptr<ApiRoute> make_pins_list_route(ServerContext& ctx);
std::unique_ptr<ApiRoute> make_pins_create_route(ServerContext& ctx);
std::unique_ptr<ApiRoute> make_pins_delete_route(ServerContext& ctx);

void register_lemonade_pins_routes(RouteRegistry& registry, ServerContext& ctx) {
    registry.add(make_pins_list_route(ctx));
    registry.add(make_pins_create_route(ctx));
    registry.add(make_pins_delete_route(ctx));
}

} // namespace lemon
