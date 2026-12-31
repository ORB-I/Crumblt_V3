# Studio plugin examples

Three small, self-contained Luau plugins that exercise the Studio plugin API
(see [docs/studio-plugins.md](../../docs/studio-plugins.md)). They are also used
as smoke checks for the plugin host.

| Example | Capabilities | What it shows |
| --- | --- | --- |
| [hello-panel](hello-panel/) | `studio_ui` | A docked panel with a text input, button and `:Update()`. |
| [scene-stats](scene-stats/) | `studio_ui`, `studio_scene_read` | Read-only queries over the Workspace hierarchy. |
| [batch-rename](batch-rename/) | `studio_ui`, `studio_scene_read`, `studio_scene_write` | One undo-grouped rename of every Workspace child. |

## Installing an example

From Studio's Developer Console (or Qt Studio's Plugins dock):

```
plugins install plugins/examples/hello-panel
plugins list
plugins enable hello-panel
```

The first `enable` asks you to consent to the plugin's declared capabilities.
Installing a folder copies it into the user plugin scope as a development
plugin; edits to that copy reload automatically (300 ms debounce) and keep the
last good instance if a reload fails.

To build a distributable archive from an example folder:

```
plugins package plugins/examples/hello-panel
```

This writes a deterministic `.crumblt-plugin` zip next to the folder.
