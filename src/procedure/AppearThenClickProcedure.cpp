#include "procedure/AppearThenClickProcedure.h"

#include <cassert>
#include <cstddef>
#include <map>
#include <queue>
#include <utility>

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASStringUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("procedure.appear_then_click");

struct ExecutionState {
    std::string last_clicked_feature_name;
    long long last_clicked_time = 0;
    long long start_time = 0;
    long long last_appeared_time = 0;
    long long last_tentative_click_time = 0;
    std::queue<std::string> last_clicked;
    std::map<std::string, int> last_clicked_counter;
    std::pair<std::pair<std::string, int>, std::pair<std::string, int>> last_clicked_pair_counter;
};

void pop_last_clicked_queue(
        ExecutionState& state,
        int max_size
)
{
    assert(max_size >= 0);
    while (static_cast<int>(state.last_clicked.size()) > max_size) {
        const std::string& front_name = state.last_clicked.front();
        auto it = state.last_clicked_counter.find(front_name);
        if (it != state.last_clicked_counter.end()) {
            --it->second;
            if (it->second <= 0) {
                state.last_clicked_counter.erase(it);
            }
        }
        state.last_clicked.pop();
    }
}

void insert_last_clicked_queue(
        ExecutionState& state,
        const std::string& feature_name,
        int max_click
)
{
    state.last_clicked.push(feature_name);
    ++state.last_clicked_counter[feature_name];

    auto& first_slot = state.last_clicked_pair_counter.first;
    auto& second_slot = state.last_clicked_pair_counter.second;

    if (first_slot.first.empty() && second_slot.first.empty()) {
        first_slot.first = feature_name;
        first_slot.second = 1;
    } else if (!first_slot.first.empty() && second_slot.first.empty()) {
        if (first_slot.first != feature_name) {
            second_slot.first = feature_name;
            second_slot.second = 1;
        } else {
            ++first_slot.second;
        }
    } else if (first_slot.first != feature_name && second_slot.first != feature_name) {
        first_slot.first = feature_name;
        first_slot.second = 1;
        second_slot.first.clear();
        second_slot.second = 0;
    } else if (first_slot.first == feature_name) {
        ++first_slot.second;
    } else if (second_slot.first == feature_name) {
        ++second_slot.second;
    }

    if (first_slot.second + second_slot.second >= max_click) {
        BAAS_LOG_WARN(
                kLog,
                "procedure.too_many_clicks",
                "max_click",
                max_click,
                "first_feature",
                first_slot.first,
                "second_feature",
                second_slot.first
        );
        throw TooManyClicksBetweenTwoClicksError("Too Many clicks between two features.");
    }
}

} // namespace

AppearThenClickProcedure::AppearThenClickProcedure(std::unique_ptr<BAASConfig> in_possible_features)
    : BaseProcedure(std::move(in_possible_features))
{
    nlohmann::json ends = possible_feature->getJson("ends");
    if (ends.is_array() || ends.is_object()) {
        for (const auto& item : ends) {
            if (item.is_string()) {
                end_feature_names.push_back(item.get<std::string>());
            }
        }
    } else if (ends.is_string()) {
        end_feature_names.push_back(ends.get<std::string>());
    }

    nlohmann::json possible_list = possible_feature->getJson("possibles", nlohmann::json::array());
    if (possible_list.is_array()) {
        for (const auto& entry : possible_list) {
            if (entry.is_array() && entry.size() >= 3) {
                possibles.push_back(_get_click_param(BAASConfig(entry)));
                possibles_feature_names.push_back(possibles.back().description);
            }
        }
    }

    max_stuck_time = static_cast<long long>(possible_feature->getDouble("max_stuck_time", 20.0) * 1000.0);
    max_click = possible_feature->getInt("max_click_times", 20);
    max_execute_time =
            static_cast<long long>(possible_feature->getDouble("max_execute_time", 6000.0) * 1000.0);

    enable_tentative_click = possible_feature->getBool("/tentative_click/0", false);
    if (enable_tentative_click) {
        tentative_click_x = possible_feature->getInt("/tentative_click/1", 640);
        tentative_click_y = possible_feature->getInt("/tentative_click/2", 360);
        tentative_click_stuck_time =
                static_cast<long long>(possible_feature->getDouble("/tentative_click/3", 10.0) * 1000.0);
    }
}

void AppearThenClickProcedure::implement(
        ProcedureContext& context,
        ProcedureResult& result,
        const ProcedurePatch* patch,
        bool skip_first_screenshot
) const
{
    result.clear();

    const long long effective_max_execute_time =
            (patch != nullptr && patch->max_execute_time_sec.has_value())
                    ? static_cast<long long>(*patch->max_execute_time_sec * 1000.0)
                    : max_execute_time;

    bool effective_tentative_enable = enable_tentative_click;
    int effective_tentative_x = tentative_click_x;
    int effective_tentative_y = tentative_click_y;
    long long effective_tentative_stuck_ms = tentative_click_stuck_time;
    if (patch != nullptr && patch->tentative_click.has_value()) {
        effective_tentative_enable = patch->tentative_click->enable;
        effective_tentative_x = patch->tentative_click->x;
        effective_tentative_y = patch->tentative_click->y;
        effective_tentative_stuck_ms =
                static_cast<long long>(patch->tentative_click->interval_sec * 1000.0);
    }

    const bool show_log = context.show_compare_log();

    ExecutionState state;
    state.start_time = context.now_ms();
    state.last_appeared_time = state.start_time;
    state.last_tentative_click_time = state.start_time;

    FeatureMatchResult match_output;
    bool skip_screenshot = skip_first_screenshot;

    while (context.is_running()) {
        if (!skip_screenshot) {
            context.update_screenshot_and_reset_features();
        } else {
            skip_screenshot = false;
        }

        const long long this_round_start_time = context.now_ms();
        if (this_round_start_time - state.start_time >= effective_max_execute_time) {
            if (kLog.should_log(BAASLogLevel::ERR)) {
                std::string ends_joined;
                std::string possibles_joined;
                BAASStringUtil::stringJoin(end_feature_names, ", ", ends_joined);
                BAASStringUtil::stringJoin(possibles_feature_names, ", ", possibles_joined);
                BAAS_LOG_ERROR(
                        kLog,
                        "procedure.max_execute_time_reached",
                        "max_execute_ms",
                        effective_max_execute_time,
                        "ends",
                        ends_joined,
                        "possibles",
                        possibles_joined
                );
            }
            throw GameStuckError("Max execute time reached.");
        }

        if (this_round_start_time - state.last_appeared_time >= max_stuck_time) {
            if (kLog.should_log(BAASLogLevel::ERR)) {
                std::string ends_joined;
                std::string possibles_joined;
                BAASStringUtil::stringJoin(end_feature_names, ", ", ends_joined);
                BAASStringUtil::stringJoin(possibles_feature_names, ", ", possibles_joined);
                BAAS_LOG_ERROR(
                        kLog,
                        "procedure.game_stuck",
                        "max_stuck_ms",
                        max_stuck_time,
                        "ends",
                        ends_joined,
                        "possibles",
                        possibles_joined
                );
            }
            throw GameStuckError("Game stuck.");
        }

        if (effective_tentative_enable &&
            (this_round_start_time - state.last_tentative_click_time >= effective_tentative_stuck_ms)) {
            context.click(
                    effective_tentative_x,
                    effective_tentative_y,
                    1,
                    1,
                    5,
                    0.0,
                    0.0,
                    0.0,
                    "Tentative Click"
            );
            state.last_tentative_click_time = context.now_ms();
        }

        for (const auto& end_feature_name : end_feature_names) {
            if (context.feature_appear(end_feature_name, match_output, show_log)) {
                BAAS_LOG_INFO(kLog, "procedure.end_matched", "feature", end_feature_name);
                result.matched_end_feature = end_feature_name;
                return;
            }
        }

        for (std::size_t i = 0; i < possibles.size(); ++i) {
            const std::string& candidate_name = possibles_feature_names[i];
            if (context.feature_appear(candidate_name, match_output, show_log)) {
                BAAS_LOG_INFO(kLog, "procedure.possible_appeared", "feature", candidate_name);
                const long long appeared_now = context.now_ms();
                state.last_appeared_time = appeared_now;
                state.last_tentative_click_time = appeared_now;

                const _click_param& param = possibles[i];
                int click_x = param.x;
                int click_y = param.y;
                if (i == 0 && patch != nullptr && patch->override_first_possible_point.has_value()) {
                    click_x = patch->override_first_possible_point->x;
                    click_y = patch->override_first_possible_point->y;
                }

                if (click_x >= 0 && click_y >= 0) {
                    const bool within_throttle =
                            (state.last_clicked_feature_name == candidate_name) &&
                            ((context.now_ms() - state.last_clicked_time) < param.interval);
                    if (!within_throttle) {
                        context.click(
                                click_x,
                                click_y,
                                param.count,
                                param.type,
                                param.offset,
                                param.click_interval,
                                param.pre_wait,
                                param.post_wait,
                                param.description
                        );

                        insert_last_clicked_queue(state, candidate_name, max_click);
                        pop_last_clicked_queue(state, max_click);

                        state.last_clicked_time = context.now_ms();
                        state.last_clicked_feature_name = candidate_name;
                    }
                }
                break;
            }
        }
    }

    if (!context.is_running()) {
        throw HumanTakeOverError("Stop signaled");
    }
}

_click_param AppearThenClickProcedure::_get_click_param(const BAASConfig& parameters)
{
    _click_param ret;
    ret.description = parameters.getString("/0");
    ret.x = parameters.getInt("/1");
    ret.y = parameters.getInt("/2");
    ret.interval = static_cast<long long>(parameters.getDouble("/3", 0.0) * 1000.0);
    ret.pre_wait = parameters.getDouble("/4", 0.0);
    ret.post_wait = parameters.getDouble("/5", 0.0);
    ret.count = parameters.getInt("/6", 1);
    ret.click_interval = parameters.getDouble("/7", 0.0);
    ret.type = static_cast<std::uint8_t>(parameters.getInt("/8", 1));
    ret.offset = parameters.getInt("/9", 5);
    return ret;
}

BAAS_NAMESPACE_END
