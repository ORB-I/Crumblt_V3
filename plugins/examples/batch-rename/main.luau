-- Batch Rename: one undo-grouped edit over the Workspace children.
-- Needs: studio_ui (panel), studio_scene_read (enumerate), studio_scene_write (rename).

local prefixText = ""
local panel

local function refresh()
    local ok, workspace = pcall(function() return studio.GetService("Workspace") end)
    if not ok or workspace == nil then
        panel:Update("status", { text = "Workspace is unavailable." })
        return
    end
    local children = workspace:GetChildren()
    panel:Update("status", { text = "Ready: " .. tostring(#children) .. " child(ren) in Workspace." })
end

local function renameAll(prefix)
    if prefix == "" then
        panel:Update("status", { text = "Enter a prefix first." })
        studio.Notify("Batch Rename: prefix is empty", "warn")
        return
    end

    local ok, workspace = pcall(function() return studio.GetService("Workspace") end)
    if not ok or workspace == nil then
        panel:Update("status", { text = "Workspace is unavailable." })
        return
    end

    local children = workspace:GetChildren()
    if #children == 0 then
        panel:Update("status", { text = "Nothing to rename." })
        return
    end

    -- Every edit between BeginUndo and EndUndo becomes one undo entry, so a
    -- single Ctrl+Z reverts the whole batch.
    studio.BeginUndo("Batch rename (" .. prefix .. ")")
    local renamed = 0
    local skipped = 0
    for _, child in ipairs(children) do
        local current = child.Name
        if type(current) == "string" and current ~= "" then
            child:GetComponent("Name").Value = prefix .. current
            renamed = renamed + 1
        else
            skipped = skipped + 1
        end
    end
    studio.EndUndo()

    local message = "Renamed " .. tostring(renamed) .. " object(s)"
    if skipped > 0 then
        message = message .. " (skipped " .. tostring(skipped) .. " without a name)"
    end
    panel:Update("status", { text = message .. ". Press Ctrl+Z to undo." })
    studio.Notify("Batch Rename: " .. message, "info")
    studio.Log(message)
end

panel = studio.CreatePanel({
    title = "Batch Rename",
    dock = "right",
    content = {
        type = "Column",
        id = "root",
        children = {
            {
                type = "Label",
                id = "help",
                text = "Adds a prefix to the name of every Workspace child.",
            },
            {
                type = "TextInput",
                id = "prefix_input",
                value = "",
                placeholder = "Prefix, e.g. Prop_",
                on_change = function(ev)
                    prefixText = tostring(ev.value or "")
                end,
            },
            {
                type = "Row",
                id = "actions",
                children = {
                    {
                        type = "Button",
                        id = "rename_btn",
                        text = "Rename children",
                        on_click = function(ev)
                            local prefix = prefixText
                            renameAll(prefix)
                            -- Keep the typed prefix after the panel rebuild.
                            panel:Update("prefix_input", { value = prefix })
                        end,
                    },
                    {
                        type = "Button",
                        id = "refresh_btn",
                        text = "Refresh",
                        on_click = function(ev)
                            refresh()
                            panel:Update("prefix_input", { value = prefixText })
                        end,
                    },
                },
            },
            { type = "Label", id = "status", text = "Ready." },
            {
                type = "Label",
                id = "note",
                text = "During Play Mode scene writes are blocked by the host.",
            },
        },
    },
})

studio.Log("Batch Rename ready")
