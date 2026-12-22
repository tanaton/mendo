# mendo User Guide

A lightweight, high-speed Markdown viewer.

## Opening Files

- Drag & drop a file onto the window (when you drop several, the second and later ones open in new windows)
- Press `Ctrl+O` or click the open file button in the title bar to open a file dialog
- Click a file in the left file pane
- Press `Ctrl+N` or choose "New Window" from the right-click menu to open the current file in a new window
- Middle-click or `Ctrl+click` an item in the file pane, or choose "Open in New Window" from its right-click menu, to open it in a new window

## Scrolling

- Mouse wheel for smooth scrolling
- `Up` / `Down` arrow keys for line-by-line scrolling
- `Page Up` / `Page Down` or `Shift+Space` / `Space` for page-by-page scrolling
- `Home` / `End` to jump to the top or bottom

## Back / Forward

- `Alt+Left` / `Alt+Right`
- Mouse side buttons (back / forward)
- Right-click and drag left or right (mouse gesture)
- Horizontal swipe on a touchpad
- The ← → buttons in the right-click menu
- The ← → buttons at the bottom-right of the document (shown when there is history)

## Search

- Press `Ctrl+F` or click the search button in the title bar to open the search bar
- `Enter` / `F3` to jump to the next match
- `Shift+Enter` / `Shift+F3` to jump to the previous match
- `Ctrl+G` / `Ctrl+Shift+G` also navigate to next / previous match
- Toggle case sensitivity
- Toggle highlight all matches
- `Escape` or `Ctrl+F` to close the search bar

## Keyboard Shortcuts

| Key | Action |
|---|---|
| `Ctrl+O` | Open file |
| `Ctrl+N` | Open a new window |
| `Ctrl+C` / `Ctrl+Insert` | Copy selected text |
| `Ctrl+Shift+C` | Copy selected text as formatted (HTML) |
| `Ctrl+A` | Select all |
| `Ctrl+1` | Toggle file pane |
| `Ctrl+2` | Toggle TOC pane |
| `Ctrl++` / `Ctrl+-` | Zoom in / Zoom out |
| `Ctrl+0` | Reset zoom |
| `Ctrl+Mouse wheel` | Zoom in / Zoom out the area under the pointer (document, file pane, or TOC pane) |
| `Ctrl+F` | Open search bar (closes it when already open) |
| `F3` / `Ctrl+G` | Next match (`Enter` also works inside the search bar) |
| `Shift+F3` / `Ctrl+Shift+G` | Previous match (`Shift+Enter` also works inside the search bar) |
| `Alt+Left` / `Alt+Right` | Back / Forward |
| `F1` | Show this help |
| `F5` | Reload file |
| `Up` / `Down` | Scroll |
| `Page Up` / `Page Down`, `Shift+Space` / `Space` | Page scroll |
| `Home` / `End`, `Ctrl+Home` / `Ctrl+End` | Jump to top / bottom |
| `Escape` | Clear selection / close search bar |

## Tips

- **TOC Pane**: Click a heading in the TOC to jump to it
- **File Pane**: Use the buttons at the top to go to the current file's folder or refresh the list
- **Show / Hide Panes**: Toggle the file pane and TOC pane from the title bar buttons or the right-click menu
- **Live Reload**: When the open file changes, it is reloaded automatically and scrolled to the changed position
- **Links**: Click to open external links in your browser / jump to headings in the page / open linked Markdown files. Middle-click or `Ctrl+click` a link to a Markdown file or a heading to open it in a new window. Hover over a link to see where it goes at the bottom left of the document (local Markdown files as full paths)
- **Text Selection**: Drag to select a range, double-click to select a word, or triple-click to select a paragraph (a line in a code block, a cell in a table). Drag past the top or bottom edge to scroll, and `Shift+click` to extend the selection
- **Code Block Copy**: Click the copy button at the top-right of a code block
- **Copy as HTML**: Press `Ctrl+Shift+C` or select "Copy as HTML" from the right-click menu to put HTML rich text on the clipboard while preserving headings, emphasis, links, and more. Pasting into Word or Outlook keeps the formatting.
- **Diagram Save / Copy**: Hover over a Mermaid diagram and use the buttons that appear at its top-right to save it as PNG or copy it to the clipboard
- **Diagram Viewer**: Use the same top-right buttons to open a diagram in its own window. Scroll with the wheel or by dragging, and zoom with the buttons at the window's top-right. The open diagram updates when you save the file
- **Image Viewer**: Click an image in the document to open it at full size in the same window (an image with a link opens the link instead). It works like the diagram viewer, and the open image updates when the image file changes
- **Open in Editor**: Select "Open in Editor" from the right-click menu to open the current file in your default editor
- **Settings**: Click the gear button in the title bar to switch the display language (applied immediately). The mendo version is shown at the bottom
- **Dark Mode**: Toggle from the title bar button or the right-click menu
- **Per-Area Zoom**: The document, file pane, and TOC pane each have their own zoom level. You can also change it from the "Zoom" row (−, +, reset) in the right-click menu, which stays open while you adjust
- **Pane Resizing**: Drag the pane border to resize
- **Reset Window Position**: Right-click the taskbar button and choose "Reset Window Position"

## Licenses

The licenses of the libraries and fonts used by mendo are listed in [Third-Party Licenses](../THIRD_PARTY_LICENSES.md).
