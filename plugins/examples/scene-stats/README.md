# Scene Stats

A read-only inspection plugin. It declares `studio_ui` and
`studio_scene_read` only; it can never modify the scene.

- **Refresh** counts the direct children of `Workspace` and lists up to 20
  names in a read-only text area.
- The current selection is shown in the panel and updated from
  `studio.SelectionChanged`.
- Uses the same node handles as the script API (`GetService("Workspace")`,
  `:GetChildren()`, `child.Name`).

## Try it

1. `plugins install plugins/examples/scene-stats`
2. `plugins enable scene-stats` and accept the `studio_ui` and
   `studio_scene_read` consent prompt.
3. Open the **Scene Stats** dock and press **Refresh**.
4. Select something in the Hierarchy; the selection line updates.
