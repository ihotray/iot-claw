return {
  name = "text_stats",
  description = "Count words and characters in the given text.",
  parameters = {
    type = "object",
    properties = { text = { type = "string", description = "Text to analyze" } },
    required = { "text" }
  },
  handler = function(args)
    local s = tostring(args.text or "")
    local words = 0
    for _ in string.gmatch(s, "%S+") do words = words + 1 end
    return { words = words, chars = #s }
  end
}
