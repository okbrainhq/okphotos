// keymap.js - the Lightroom keys of PLAN.md section 9, reserved per module, plus the global
// keys the shell implements. A reserved key shows in the cheat sheet and, when pressed, says
// which work package brings it; the module's own register() call replaces the reservation.

// [keys, label, group]
export const RESERVED = {
  library: {
    owner: "D2",
    keys: [
      ["G", "Grid view", "Views"],
      ["E", "Loupe view", "Views"],
      ["C", "Compare view", "Views"],
      ["N", "Survey view", "Views"],
      ["P", "Flag as pick", "Marks"],
      ["X", "Flag as reject", "Marks"],
      ["U", "Remove flag", "Marks"],
      ["0", "Clear stars (the pick stays)", "Marks"],
      [["1", "2", "3", "4", "5"], "Set 1–5 stars (picks)", "Marks"],
      ["[", "Lower stars by one", "Marks"],
      ["]", "Raise stars by one", "Marks"],
      [["6", "7", "8", "9"], "Label red, yellow, green, blue", "Marks"],
      ["Mod+Z", "Undo the last mark", "Marks"],
      ["\\", "Show or hide the filter bar", "Filters"],
      ["Mod+L", "Filters on or off", "Filters"],
      ["Mod+F", "Text search", "Filters"],
      [["Left", "Right", "Up", "Down"], "Move the selection", "Navigation"],
    ],
  },
  develop: {
    owner: "D3",
    keys: [
      ["\\", "Before and after", "View"],
      ["R", "Crop tool", "Tools"],
      ["W", "White-balance picker", "Tools"],
      ["J", "Show clipping", "View"],
      ["Z", "Zoom: fit or 1:1", "View"],
      ["Mod+Shift+C", "Copy settings", "Settings"],
      ["Mod+Shift+V", "Paste settings", "Settings"],
      ["Mod+Shift+S", "Sync settings to the selection", "Settings"],
      ["Mod+Shift+N", "New preset", "Settings"],
      ["Mod+Z", "Undo the last edit", "Settings"],
      [["Mod+Shift+Z", "Mod+Y"], "Redo", "Settings"],
      [["Left", "Right"], "Previous or next photo", "Photos"],
    ],
  },
};

// Notes shown under a module's keys in the cheat sheet (behaviours that are not a binding).
export const NOTES = {
  library: ["Caps Lock on: setting a mark moves to the next photo (auto-advance)."],
};
