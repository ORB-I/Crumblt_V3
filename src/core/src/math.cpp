#include "crumblt/core/math.hpp"

namespace crumblt::math {

void print_transform(const Transform& transform) {
    std::cout << "Transform(pos: ["
              << transform.position.x << ", "
              << transform.position.y << ", "
              << transform.position.z << "], scale: ["
              << transform.scale.x << ", "
              << transform.scale.y << ", "
              << transform.scale.z << "])\n";
}

} // namespace crumblt::math
