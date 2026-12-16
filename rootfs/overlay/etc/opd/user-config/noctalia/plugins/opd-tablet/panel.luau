--!nonstrict
-- OPD2407 tablet control panel.
local status = nil
local isOpen = false
local polling = false
local localChangeUntil = 0

local ORIENTS = { "normal", "90", "180", "270" }
local ORIENT_LABELS = { normal = "横屏 0°", ["90"] = "竖屏 90°", ["180"] = "横屏 180°", ["270"] = "竖屏 270°" }
local SCALES = { "1", "1.25", "1.5", "1.75", "2" }

local function scaleIndex(v)
  local cur = tonumber(v) or 1.5
  local best = 0
  local bestd = 1e9
  for i, s in ipairs(SCALES) do
    local d = math.abs(cur - tonumber(s))
    if d < bestd - 1e-6 then
      bestd = d
      best = i - 1
    end
  end
  return best
end

local function labelFor(t)
  return ORIENT_LABELS[t] or ("方向 " .. tostring(t))
end

local function orientIndex(t)
  for i, v in ipairs(ORIENTS) do
    if v == t then
      return i - 1
    end
  end
  return 0
end

local function luxText(v)
  if type(v) ~= "number" then
    return "--"
  end
  if v >= 100 then
    return string.format("%.0f", v)
  end
  return string.format("%.1f", v)
end

local function penState(st)
  if st.pen ~= true then
    return "未运行", "error"
  end
  if st.pen_connected == true then
    local t = "已连接"
    if type(st.pen_battery) == "number" then
      t = t .. " · " .. tostring(st.pen_battery) .. "%"
    end
    return t, "primary"
  end
  if st.pen_present == true then
    if type(st.pen_battery) == "number" then
      return "在充电位 · " .. tostring(st.pen_battery) .. "%", "on_surface/0.7"
    end
    return "在充电位", "on_surface/0.7"
  end
  return "未连接", "on_surface/0.7"
end

local function summaryLine(st)
  local parts = {
    labelFor(st.transform),
    tostring(st.refresh or "--") .. " Hz",
    "亮度 " .. tostring(st.brightness or "--") .. "%",
    "环境光 " .. luxText(st.lux) .. " lux",
  }
  return table.concat(parts, "  ·  ")
end

local function publish(st)
  status = st
  noctalia.state.set("tablet_status", st)
end

local function fetchStatus()
  if polling then
    return
  end
  polling = true
  noctalia.runAsync({ "opd-tabletctl", "status" }, function(res)
    polling = false
    if res ~= nil and res.exitCode == 0 then
      local st = noctalia.json.decode(res.stdout)
      if type(st) == "table" then
        if status ~= nil and os.time() < localChangeUntil then
          st.brightness = status.brightness
          st.autobright = status.autobright
        end
        publish(st)
        if isOpen then
          render()
        end
      end
    end
  end)
end

local function section(title, children)
  return ui.column({
    gap = 10,
    padding = 14,
    radius = 12,
    fill = "surface_container/0.55",
  }, {
    ui.label({ text = title, fontSize = 12, fontWeight = "semibold", color = "on_surface/0.65" }),
    table.unpack(children),
  })
end

function render()
  local header = ui.row({ gap = 10, align = "center" }, {
    ui.glyph({ name = "device-tablet", size = 22, color = "primary" }),
    ui.label({ text = "OPD 平板控制", fontSize = 17, fontWeight = "bold", flexGrow = 1 }),
    ui.button({
      glyph = "close",
      variant = "ghost",
      controlSize = "sm",
      tooltip = "关闭",
      onClick = "closePanel",
    }),
  })

  if status == nil then
    panel.render(ui.column({ gap = 14, padding = 18, flexGrow = 1 }, {
      header,
      ui.label({ text = "正在读取设备状态…", color = "on_surface/0.7" }),
    }))
    return
  end

  local st = status
  local autoRotate = st.rotation_mode == "auto"
  local penLabel, penColor = penState(st)

  local displaySection = section("显示", {
    ui.row({ gap = 12, align = "center" }, {
      ui.label({ text = "自动旋转", fontSize = 14, flexGrow = 1 }),
      ui.label({ text = autoRotate and "跟随传感器" or "已锁定", fontSize = 12, color = "on_surface/0.6" }),
      ui.toggle({ checked = autoRotate, onChange = "onToggleRotate" }),
    }),
    ui.row({ gap = 12, align = "center" }, {
      ui.label({ text = "屏幕方向", fontSize = 14, flexGrow = 1 }),
      ui.segmented({
        width = 250,
        options = {
          { label = "0°", value = "normal", tooltip = "横屏 0°" },
          { label = "90°", value = "90", tooltip = "竖屏 90°" },
          { label = "180°", value = "180", tooltip = "横屏 180°" },
          { label = "270°", value = "270", tooltip = "竖屏 270°" },
        },
        selectedIndex = orientIndex(st.transform),
        onChange = "onOrientation",
      }),
    }),
    ui.row({ gap = 12, align = "center" }, {
      ui.label({ text = "屏幕刷新率", fontSize = 14, flexGrow = 1 }),
      ui.segmented({
        width = 250,
        options = {
          { label = "60 Hz 省电", value = "60" },
          { label = "120 Hz 流畅", value = "120" },
        },
        selectedIndex = st.refresh == 120 and 1 or 0,
        onChange = "onRefresh",
      }),
    }),
    ui.row({ gap = 12, align = "center" }, {
      ui.label({ text = "界面缩放", fontSize = 14, flexGrow = 1 }),
      ui.label({
        text = string.format("%d%%", math.floor((tonumber(st.scale) or 1.5) * 100 + 0.5)),
        fontSize = 12,
        color = "on_surface/0.6",
      }),
    }),
    ui.segmented({
      width = 400,
      options = {
        { label = "100%", value = "1" },
        { label = "125%", value = "1.25" },
        { label = "150%", value = "1.5" },
        { label = "175%", value = "1.75" },
        { label = "200%", value = "2" },
      },
      selectedIndex = scaleIndex(st.scale),
      onChange = "onScale",
    }),
    ui.row({ gap = 10, align = "center" }, {
      ui.glyph({ name = "brightness", size = 16, color = "on_surface/0.7" }),
      ui.label({ text = "屏幕亮度", fontSize = 14, flexGrow = 1 }),
      ui.label({ text = tostring(st.brightness or "--") .. "%", fontSize = 12, color = "on_surface/0.6" }),
    }),
    ui.slider({
      min = 5,
      max = 100,
      step = 1,
      value = tonumber(st.brightness) or 50,
      controlSize = "md",
      onChange = "onBrightness",
      onDragEnd = "onBrightnessEnd",
    }),
  })

  local inputSection = section("输入与感知", {
    ui.row({ gap = 12, align = "center" }, {
      ui.label({ text = "屏幕键盘", fontSize = 14, flexGrow = 1 }),
      ui.label({ text = st.osk and "已显示" or "已隐藏", fontSize = 12, color = "on_surface/0.6" }),
      ui.toggle({ checked = st.osk == true, onChange = "onToggleOsk" }),
    }),
    ui.row({ gap = 12, align = "center" }, {
      ui.label({ text = "自动亮度", fontSize = 14, flexGrow = 1 }),
      ui.label({ text = st.autobright and "跟随环境光" or "手动", fontSize = 12, color = "on_surface/0.6" }),
      ui.toggle({ checked = st.autobright == true, onChange = "onToggleAutobright" }),
    }),
    ui.row({ gap = 12, align = "center" }, {
      ui.glyph({ name = "writing", size = 16, color = "on_surface/0.7" }),
      ui.label({ text = "手写笔服务", fontSize = 14, flexGrow = 1 }),
      ui.label({
        text = penLabel,
        fontSize = 12,
        color = penColor,
      }),
    }),
  })

  local footer = ui.row({ gap = 10, align = "center" }, {
    ui.label({ text = summaryLine(st), fontSize = 12, color = "on_surface/0.7", flexGrow = 1 }),
    ui.button({ text = "刷新", glyph = "refresh", variant = "secondary", controlSize = "sm", onClick = "onRefreshStatus" }),
  })

  panel.render(ui.column({ gap = 12, padding = 18, flexGrow = 1 }, {
    header,
    displaySection,
    inputSection,
    footer,
  }))
end

function onOpen(_context)
  isOpen = true
  panel.setWantsSecondTicks(true)
  if status ~= nil then
    render()
  end
  fetchStatus()
end

function onClose()
  isOpen = false
end

function update()
  if isOpen then
    fetchStatus()
  end
end

function closePanel()
  panel.close()
end

function onRefreshStatus()
  fetchStatus()
end

function onToggleRotate(value)
  local enabled = tostring(value) == "true"
  noctalia.runAsync({ "opd-tabletctl", "rotation-mode", enabled and "auto" or "manual" }, function()
    fetchStatus()
  end)
end

function onOrientation(index, value)
  local target = value
  if type(target) ~= "string" or target == "" then
    local i = tonumber(index) or 0
    target = ORIENTS[i + 1] or "normal"
  end
  noctalia.runAsync({ "opd-tabletctl", "rotate", target }, function()
    fetchStatus()
  end)
end

function onRefresh(index, value)
  local hz = value
  if hz ~= "60" and hz ~= "120" then
    hz = tostring(index) == "1" and "120" or "60"
  end
  noctalia.runAsync({ "opd-tabletctl", "refresh", hz }, function()
    fetchStatus()
  end)
end

function onScale(index, value)
  local s = value
  if type(s) ~= "string" or s == "" then
    s = SCALES[(tonumber(index) or 0) + 1] or "1.5"
  end
  noctalia.runAsync({ "opd-tabletctl", "scale", s }, function()
    fetchStatus()
  end)
end

function onToggleOsk(value)
  local sub = tostring(value) == "true" and "show" or "hide"
  noctalia.runAsync({ "opd-tabletctl", "osk", sub }, function()
    fetchStatus()
  end)
end

function onToggleAutobright(value)
  local sub = tostring(value) == "true" and "on" or "off"
  noctalia.runAsync({ "opd-tabletctl", "autobright", sub }, function()
    fetchStatus()
  end)
end

local function clampBrightness(value)
  local v = tonumber(value)
  if v == nil then
    return nil
  end
  v = math.floor(v + 0.5)
  if v < 5 then v = 5 end
  if v >100 then v = 100 end
  return v
end

function onBrightness(value)
  local v = clampBrightness(value)
  if v == nil or status == nil then
    return
  end
  if v == clampBrightness(status.brightness) then
    return
  end
  localChangeUntil = os.time() + 3
  status.brightness = v
  noctalia.runAsync({ "opd-tabletctl", "brightness", tostring(v) }, function() end)
  render()
end

function onBrightnessEnd(value)
  local v = clampBrightness(value)
  if v == nil then
    v = status and clampBrightness(status.brightness) or nil
  end
  if v == nil then
    return
  end
  localChangeUntil = os.time() + 3
  local disableAuto = false
  if status ~= nil then
    status.brightness = v
    if status.autobright then
      disableAuto = true
      status.autobright = false
    end
  end
  local function applyBrightness()
    noctalia.runAsync({ "opd-tabletctl", "brightness", tostring(v) }, function()
      localChangeUntil = 0
      fetchStatus()
    end)
  end
  if disableAuto then
    noctalia.runAsync({ "opd-tabletctl", "autobright", "off" }, function()
      applyBrightness()
    end)
  else
    applyBrightness()
  end
end

noctalia.state.watch("tablet_status", function(st)
  if type(st) ~= "table" then
    return
  end
  if status ~= nil and os.time() < localChangeUntil then
    st.brightness = status.brightness
    st.autobright = status.autobright
  end
  status = st
  if isOpen then
    render()
  end
end)

noctalia.setUpdateInterval(1500)
