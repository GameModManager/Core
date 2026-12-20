#include "engine/mod/fomod/condition_tester.h"

#include "engine/mod/fomod/fomod_utils.h"
#include "engine/log/logger.h"

#include <algorithm>
#include <charconv>
#include <cstdint>

namespace engine {

bool FomodConditionTester::isStepVisible(
    const std::shared_ptr<FlagMap> &flags,
    const CompositeDependency &compositeDependency, int stepIndex,
    const std::vector<std::shared_ptr<StepViewModel>> &steps) const {
  // A caller can supply a map containing later or now-hidden selections.
  // Replay only setters present in that map, in visible step order.
  auto visible = std::make_shared<FlagMap>();
  for (int i = 0; i < stepIndex && i < static_cast<int>(steps.size()); ++i) {
    if (!testCompositeDependency(visible, steps[i]->getVisibilityConditions()))
      continue;
    for (const auto &group : steps[i]->getGroups()) {
      for (const auto &plugin : group->getPlugins()) {
        const auto &conditions = plugin->getConditionFlags();
        if (conditions.empty())
          continue;
        const auto &flag = conditions.front();
        const auto setters = flags->getPluginsSettingFlag(flag.name, flag.value);
        if (std::find(setters.begin(), setters.end(), plugin) != setters.end())
          visible->setFlagsForPlugin(plugin);
      }
    }
  }
  return testCompositeDependency(visible, compositeDependency);
}

bool FomodConditionTester::testCompositeDependency(
    const std::shared_ptr<FlagMap> &flags,
    const CompositeDependency &compositeDependency) const {
  const auto fileDependencies   = compositeDependency.fileDependencies;
  const auto flagDependencies   = compositeDependency.flagDependencies;
  const auto gameDependencies   = compositeDependency.gameDependencies;
  const auto nestedDependencies = compositeDependency.nestedDependencies;
  const auto globalOperatorType = compositeDependency.operatorType;

  // For the globalOperatorType: evaluate all conditions and store the
  // results, then combine. Deliberately NOT short-circuiting (matches MO2).
  std::vector<bool> results;
  for (const auto &fileDependency : fileDependencies) {
    results.emplace_back(testFileDependency(fileDependency));
  }
  for (const auto &flagDependency : flagDependencies) {
    results.emplace_back(testFlagDependency(flags, flagDependency));
  }
  for (const auto &gameDependency : gameDependencies) {
    results.emplace_back(testGameDependency(gameDependency));
  }
  for (const auto &nestedDependency : nestedDependencies) {
    results.emplace_back(testCompositeDependency(flags, nestedDependency));
  }

  if (globalOperatorType == OperatorTypeEnum::AND) {
    return std::all_of(results.begin(), results.end(), [](const bool result) {
      return result;
    });
  }
  return std::any_of(results.begin(), results.end(), [](const bool result) {
    return result;
  });
}

bool FomodConditionTester::testFlagDependency(const std::shared_ptr<FlagMap> &flags,
                                              const FlagDependency &flagDependency) {
  // Every instance of this flag being set in the map.
  const auto flagList = flags->getFlagsByKey(flagDependency.flag);

  // Find the first instance of this flag being set (in the order specified
  // by getFlagsByKey).
  if (flagList.empty()) {
    // If the dependency value is an empty string, it means this flag should be unset.
    // So if we don't have any value for this flag, the result is true.
    return flagDependency.value.empty();
  }

  return flagList.front().second == flagDependency.value;
}

bool FomodConditionTester::testFileDependency(
    const FileDependency &fileDependency) const {
  const std::string &pluginName = fileDependency.file;
  const auto pluginState        = getFileDependencyState(pluginName);
  return pluginState == fileDependency.state;
}

bool FomodConditionTester::testGameDependency(
    const GameDependency &gameDependency) const {
  const auto gameVersion = mGameVersionProvider ? mGameVersionProvider->game_version()
                                                : std::string{};
  Logger::instance().debug("Comparing condition version " + gameDependency.version +
                           " against " + gameVersion);
  auto numeric_components = [](const std::string &v) {
    std::vector<std::uint64_t> parts;
    size_t pos = 0;
    while (pos <= v.size()) {
      size_t dot       = v.find('.', pos);
      std::string part = v.substr(pos, dot == std::string::npos ? dot : dot - pos);
      std::uint64_t value = 0;
      const auto end = part.data() + part.size();
      const auto parsed = std::from_chars(part.data(), end, value);
      if (parsed.ec != std::errc{} || parsed.ptr != end)
        return std::vector<std::uint64_t>{};
      parts.push_back(value);
      if (dot == std::string::npos)
        break;
      pos = dot + 1;
    }
    return parts;
  };
  auto required      = numeric_components(gameDependency.version);
  auto actual        = numeric_components(gameVersion);
  if (actual.empty() || required.empty()) {
    Logger::instance().warn("FOMOD game version unknown or invalid (installed '" +
                            gameVersion + "', required '" + gameDependency.version +
                            "'). Version condition failed.");
    return false;
  }
  const size_t count = std::max(required.size(), actual.size());
  for (size_t i = 0; i < count; ++i) {
    const std::uint64_t left  = i < required.size() ? required[i] : 0;
    const std::uint64_t right = i < actual.size() ? actual[i] : 0;
    if (left != right)
      return left <= right;
  }
  return true;
}

FileDependencyTypeEnum
FomodConditionTester::getFileDependencyState(const std::string &fileName) const {
  FileDependencyTypeEnum state = FileDependencyTypeEnum::Missing;
  if (mFileStateResolver != nullptr) {
    state = mFileStateResolver->file_state(fileName);
  } else {
    Logger::instance().warn(
        "FomodConditionTester: no file-state resolver; assuming file '" + fileName +
        "' is missing");
  }

  return state;
}

PluginTypeEnum FomodConditionTester::getPluginTypeDescriptorState(
    const std::shared_ptr<Plugin> &plugin,
    const std::shared_ptr<FlagMap> &flags) const {
  // A plugin's ConditionFlags aren't the same thing as a step visibility
  // one. A plugin's ConditionFlags are toggled based on the selection state
  // of the plugin. We only evaluate the typeDescriptor here.

  // We will return the 'winning' type or the default. If multiple conditions
  // are met, the first matching pattern wins (FOMOD Plus semantics).
  const auto &dependencyType = plugin->typeDescriptor.dependencyType;
  for (const auto &pattern : dependencyType.patterns.patterns) {
    if (testCompositeDependency(flags, pattern.dependencies)) {
      return pattern.type;
    }
  }

  // Sometimes authors do this.
  if (plugin->typeDescriptor.type != PluginTypeEnum::Optional) {
    return plugin->typeDescriptor.type;
  }
  if (plugin->typeDescriptor.dependencyType.defaultType.has_value()) {
    return plugin->typeDescriptor.dependencyType.defaultType.value();
  }
  return PluginTypeEnum::Optional;
}

}  // namespace engine
