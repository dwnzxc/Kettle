#pragma once
#include "accounts.hpp"

namespace kettle {
class Application;
int run_gui(Application* application, bool choose, bool check = false, const Path& previews = {});
}
