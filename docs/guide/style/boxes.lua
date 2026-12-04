-- boxes.lua: the Headroom guide's pandoc Lua filter (LaTeX output only).
--
--   ::: note | ::: warning | ::: status     the tcolorbox environments hrnote, hrwarning, hrstatus
--   (an attribute title="..." gives the box its heading; otherwise Note, Warning or Status)
--   a code block with no language, or text  fvextra's Verbatim on the shaded ground, so long lines
--                                           wrap instead of running off the page
--   include="FILE" size="scriptsize"        the same, with the text read from FILE, at that size
--   inline code                             \texttt, with break opportunities in long names
--   table headers                           bold
--
-- Everything else passes through untouched.

local kinds = {
  note = { "hrnote", "Note" },
  warning = { "hrwarning", "Warning" },
  status = { "hrstatus", "Status" },
}

local escapes = {
  ["\\"] = "\\textbackslash{}", ["%"] = "\\%", ["#"] = "\\#", ["&"] = "\\&", ["{"] = "\\{",
  ["}"] = "\\}", ["_"] = "\\_", ["$"] = "\\$", ["^"] = "\\^{}", ["~"] = "\\~{}",
}

local function latex_escape(s)
  return (s:gsub("[\\%%#&{}_%$%^~]", escapes))
end

function Div(el)
  if FORMAT ~= "latex" then return nil end
  for _, class in ipairs(el.classes) do
    local kind = kinds[class]
    if kind then
      local title = el.attributes["title"] or kind[2]
      local out = { pandoc.RawBlock("latex", "\\begin{" .. kind[1] .. "}{" .. latex_escape(title) .. "}") }
      for _, block in ipairs(el.content) do
        table.insert(out, block)
      end
      table.insert(out, pandoc.RawBlock("latex", "\\end{" .. kind[1] .. "}"))
      return out
    end
  end
  return nil
end

local plain = { text = true, output = true, plain = true }

-- A code block with include="FILE" takes its text from FILE, read as bytes relative to the folder
-- pandoc runs in (build.py runs it in docs/guide), so a listing such as `headroom config --defaults`
-- is reproduced exactly. size="scriptsize" (or another size command) sets its type size.
function CodeBlock(el)
  if FORMAT ~= "latex" then return nil end
  local text = el.text
  local include = el.attributes["include"]
  if include then
    local f = io.open(include, "rb")
    if not f then error("boxes.lua: cannot read " .. include) end
    text = f:read("a"):gsub("\r\n", "\n"):gsub("\n+$", "")
    f:close()
  end
  local class = el.classes[1]
  if include or class == nil or plain[class] then
    local size = el.attributes["size"]
    local options = size and ("[fontsize=\\" .. size .. "]") or ""
    return pandoc.RawBlock("latex",
      "\\begin{Shaded}\n\\begin{Verbatim}" .. options .. "\n" .. text .. "\n\\end{Verbatim}\n\\end{Shaded}")
  end
  return nil
end

-- Inline code, escaped as pandoc escapes it, with a break opportunity (\hrbrk, header.tex) after
-- each separator that follows a letter or a digit, in any piece longer than twelve characters: a
-- long path or option name can then wrap instead of running into the margin.
local code_escapes = {
  ["\\"] = "\\textbackslash{}", ["{"] = "\\{", ["}"] = "\\}", ["$"] = "\\$", ["&"] = "\\&",
  ["#"] = "\\#", ["%"] = "\\%", ["_"] = "\\_", ["^"] = "\\textasciicircum{}",
  ["~"] = "\\textasciitilde{}", ["["] = "{[}", ["]"] = "{]}", [" "] = "\\ ",
}
local separators = {
  ["\\"] = true, ["/"] = true, ["_"] = true, ["-"] = true, ["."] = true, [","] = true,
  ["+"] = true, [":"] = true, ["="] = true,
}

function Code(el)
  if FORMAT ~= "latex" then return nil end
  local chars = {}
  for _, c in utf8.codes(el.text) do table.insert(chars, utf8.char(c)) end
  local has_separator = false
  for _, ch in ipairs(chars) do
    if separators[ch] or ch == " " then has_separator = true end
  end
  local out, seen_word = {}, false
  for i, ch in ipairs(chars) do
    local nxt = chars[i + 1]
    table.insert(out, code_escapes[ch] or ch)
    if ch == "-" and nxt == "-" then table.insert(out, "{}") end  -- never a dash ligature
    if ch:match("[%w]") then seen_word = true end
    if #chars > 12 and seen_word and separators[ch] and nxt and not separators[nxt] and nxt ~= " " then
      table.insert(out, "\\hrbrk{}")
    elseif #chars > 18 and not has_separator and ch:match("%l") and nxt and nxt:match("%u") then
      table.insert(out, "\\hrbrk{}")  -- a long CamelCase name, such as NtQuerySystemInformation
    end
  end
  return pandoc.RawInline("latex", "\\texttt{" .. table.concat(out) .. "}")
end

function Table(tbl)
  if FORMAT ~= "latex" then return nil end
  local head = tbl.head
  local rows = head.rows
  for i, row in ipairs(rows) do
    local cells = row.cells
    for j, cell in ipairs(cells) do
      local bold = {}
      for _, block in ipairs(cell.contents) do
        if block.t == "Plain" or block.t == "Para" then
          table.insert(bold, pandoc.Plain({ pandoc.Strong(block.content) }))
        else
          table.insert(bold, block)
        end
      end
      cell.contents = bold
      cells[j] = cell
    end
    row.cells = cells
    rows[i] = row
  end
  head.rows = rows
  tbl.head = head
  return tbl
end
