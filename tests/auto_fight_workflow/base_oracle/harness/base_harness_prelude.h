#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <typeinfo>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#define private public
#define protected public
#include "module/auto_fight/actions/auto_fight_act.h"
#include "module/auto_fight/actions/acc_handler.h"
#include "module/auto_fight/actions/auto_handler.h"
#include "module/auto_fight/actions/restart_handler.h"
#include "module/auto_fight/actions/skip_ani_handler.h"
#include "module/auto_fight/actions/skill_handler.h"
#undef protected
#undef private
