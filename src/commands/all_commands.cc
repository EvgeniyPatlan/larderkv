#include "commands/all_commands.h"

namespace larderkv {

void RegisterAllCommands(CommandRegistry& registry) {
  RegisterConnectionCommands(registry);
  RegisterServerCommands(registry);
  RegisterStringCommands(registry);
  RegisterStringEditCommands(registry);
  RegisterCounterCommands(registry);
  RegisterLcsCommand(registry);
  RegisterKeyspaceCommands(registry);
  RegisterExpireCommands(registry);
  RegisterScanCommands(registry);
  RegisterHashCommands(registry);
  RegisterSetCommands(registry);
  RegisterSetAlgebraCommands(registry);
  RegisterListCommands(registry);
  RegisterListEditCommands(registry);
  RegisterBlockingListCommands(registry);
  RegisterZsetCommands(registry);
  RegisterZsetRangeCommands(registry);
  RegisterZsetPopCommands(registry);
  RegisterZsetAlgebraCommands(registry);
  RegisterBlockingZsetCommands(registry);
  RegisterElementScanCommands(registry);
  RegisterMultiCommands(registry);
  RegisterScriptCommands(registry);
  RegisterDebugCommands(registry);
  RegisterReplicationCommands(registry);
  RegisterWaitCommand(registry);
  RegisterClusterxCommand(registry);
  RegisterClusterCommands(registry);
  RegisterObjectCommands(registry);
  RegisterMemoryCommands(registry);
}

}  // namespace larderkv
