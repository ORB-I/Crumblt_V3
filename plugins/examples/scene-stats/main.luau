-- Scene Stats: read-only inspection of the Workspace hierarchy.
-- Needs: studio_ui (panel), studio_scene_read (Workspace queries, Selection).

local panel
local selectionLabel = "Selection: (none)"

local function describeSelection()
    local ok, sel = pcall(function() return studio.Selection:Get() end)
    if not ok or sel == nil then
        return "Selection: (none)"
    end
    return "Selection: " .. tostring(sel.Name or "?")
end

local function collectStats()
    local lines = {}
    local count = 0
    local ok, workspace = pcall(function() return studio.GetService("Workspace") end)
    if not ok or workspace == nil then
        return "Workspace is unavailable.", 0
    end
    local children = workspace:GetChildren()
    count = #children
    for _, child in ipairs(children) do
        if #lines < 20 then
            table.insert(lines, "- " .. tostring(child.Name or "?"))
        end
    end
    if count > #lines then
        table.insert(lines, "... and " .. tostring(count - #lines) .. " more")
    end
    return table.concat(lines, "\n"), count
end

local function refresh()
    local listing, count = collectStats()
    local summary = "Objects in Workspace: " .. tostring(count)
    panel:Update("summary", { text = summary })
    panel:Update("names", { value = listing })
    panel:Update("selection", { text = selectionLabel })
    studio.Log("refreshed: " .. tostring(count) .. " workspace children")
end

panel = studio.CreatePanel({
    title = "Scene Stats",
    dock = "right",
    content = {
        type = "Column",
        id = "root",
        children = {
            { type = "Label", id = "summary", text = "Objects in Workspace: (not scanned yet)" },
            { type = "Label", id = "selection", text = selectionLabel },
            {
                type = "Button",
                id = "refresh_btn",
                text = "Refresh",
                on_click = function(ev)
                    selectionLabel = describeSelection()
                    refresh()
                end,
            },
            { type = "Separator", id = "sep" },
            { type = "TextArea", id = "names", value = "", placeholder = "Press Refresh to list Workspace children." },
        },
    },
})

studio.SelectionChanged:Connect(function()
    selectionLabel = describeSelection()
    panel:Update("selection", { text = selectionLabel })
end)

studio.Log("Scene Stats ready")
