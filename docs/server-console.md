# Server terminal commands

`crumblt-server` reads commands from standard input while the 20Hz simulation
loop runs. Type a command in the server's terminal window and press Enter.

| Command | Description |
| --- | --- |
| `load [pathname]` | Load a room snapshot JSON file, replace the authoritative world, and reload room/folder scripts. |
| `save` | Write the current world to the active room file immediately. |
| `status` | Show the active room file, room name, tick, entity count, loaded script count, and client count. |
| `help` | List available commands. |
| `quit` / `exit` / `stop` | Stop the server cleanly (same as Ctrl+C). |

## `load` behavior

- Paths may be absolute or relative to the server's working directory. Quote paths
  containing spaces: `load "rooms/my room.json"`.
- Invalid or missing files are rejected without changing the current world.
- A valid load replaces all entities with the snapshot contents, rebuilds entity
  ID mappings and script runtimes for the loaded room, and disconnects connected
  clients so they can reconnect and resync against the new world.
- Session avatars are connection-scoped and are never kept from the loaded JSON.
- The loaded file becomes the **active room file**: `save`, periodic auto-save,
  and shutdown persistence write back to that path.
- Script selection follows the normal server rules (`--script` override, manifest
  script override, active room `Script` components). Loose files in `scripts/` are
  module storage only and are never autoloaded.
