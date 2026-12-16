-- OPD2407: auto-rotation toggle (rotation_mode auto/manual).
local mode = "auto"

local function render()
  shortcut.setLabel("自动旋转")
  shortcut.setIcon("rotate-clockwise")
  shortcut.setActive(mode == "auto")
  shortcut.setEnabled(true)
end

local function applyStatus(st)
  if type(st) ~= "table" then
    return
  end
  if st.rotation_mode ~= nil then
    mode = tostring(st.rotation_mode)
  end
  render()
end

noctalia.state.watch("tablet_status", applyStatus)

local function fetch()
  noctalia.runAsync({ "opd-tabletctl", "status" }, function(res)
    if res ~= nil and res.exitCode == 0 then
      local st = noctalia.json.decode(res.stdout)
      if type(st) == "table" then
        noctalia.state.set("tablet_status", st)
        applyStatus(st)
      end
    end
  end)
end

function onClick()
  noctalia.runAsync({ "opd-tabletctl", "rotation-toggle" }, function()
    fetch()
  end)
end

render()
fetch()
