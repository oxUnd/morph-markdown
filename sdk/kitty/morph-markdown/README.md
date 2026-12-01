# MorphMarkdown Kitty SDK

The Kitty SDK renders streamed CommonMark/GFM as terminal text and sends math
bitmaps with the Kitty graphics protocol. It works in Kitty and other terminal
emulators that implement the protocol.

The SDK is built by the repository's root CMake project:

```sh
./scripts/prepare-third-party.sh
cmake -S . -B build \
  -DMORPH_MARKDOWN_BUILD_KITTY=ON \
  -DMORPH_MARKDOWN_BUILD_KITTY_DEMO=OFF
cmake --build build --target morph-markdown-kitty
```

Link to `MorphMarkdown::Kitty` when this repository is included with
`add_subdirectory`, then include `morph_markdown_kitty.h`.

```c
struct morph_md_kitty_options options = {0};
options.font_path = "/path/to/STIXTwoMath-Regular.ttf";
options.features = MORPH_MD_FEATURE_GFM | MORPH_MD_FEATURE_MATH;
options.terminal_fd = STDOUT_FILENO;
options.content_padding_top_rows = 1;
options.content_padding_right_columns = 4;
options.content_padding_bottom_rows = 1;
options.content_padding_left_columns = 4;
options.initial_cursor_column = 0;

struct morph_md_kitty *renderer = morph_md_kitty_create(&options);
morph_md_kitty_append(renderer, markdown, strlen(markdown), 1);
morph_md_kitty_render(renderer);
morph_md_kitty_destroy(renderer);
```

By default output goes to `stdout`. Set `options.write` and `options.user_data`
to route the UTF-8, ANSI and Kitty protocol byte stream elsewhere. The callback
must return zero on success.

Fenced code blocks render between two horizontal rules with a colored language
label and ANSI syntax highlighting. Code lines have no decorative prefix, so
they can be selected and copied directly.
Inline code renders without its Markdown delimiters, using padded reverse-video
terminal styling, and remains an atomic inline item.
The built-in highlighter recognizes C, C++, Java, Python, Rust, Go,
JavaScript/TypeScript, Ruby, PHP, Swift, Kotlin, Scala, shell, SQL, Lua, Perl,
Haskell, R, Make, TOML, YAML, JSON, CSS and HTML, including common aliases such
as `js`, `ts`, `py`, `rs`, `sh`, `c++`, `htm` and `xhtml`. HTML `<style>` and
`<script>` bodies continue as CSS and JavaScript. Unknown or omitted languages
remain uncolored.

Local PNG images are transmitted directly with the Kitty graphics protocol.
Block images are scaled down only when necessary to fit the content viewport;
table images keep their intrinsic cell size and participate in column and row
measurement. Invalid files, non-PNG formats, remote URLs and videos render a
text placeholder when no media callback is configured.

Set `image_max_width_columns` and `image_max_height_rows` to limit block image
previews further while preserving aspect ratio and avoiding enlargement. Zero
adds no extra limit. Enable `image_caption` to show `(original path or URL · alt)`
below block images. Captions use the Markdown source URL rather than a loader's
temporary file, and flatten alt formatting to plain text. The path or URL uses
an OSC 8 hyperlink; local paths link to absolute `file://` URLs with path bytes
percent-encoded. Table images retain their existing layout and do not gain captions.

Set `options.media` and `options.media_user_data` to receive media references
the SDK could not render directly. The SDK removes a leading `file://` prefix
before invoking the callback. Media callbacks replace the placeholder and run
in document order between the surrounding text writes, including during
incremental rendering; they are not deferred until finalization.

Math bitmaps are transmitted at their native pixel dimensions. The SDK uses
Kitty's no-cursor-movement placement policy and reserves the corresponding
terminal columns without requesting image scaling. Math requires a valid
`font_path`; a renderer created with `NULL` options enables GFM text rendering
without math.

Content padding is measured in terminal rows and columns. Right padding reduces
the width available to normal text and table layout. Tables use intrinsic
column sizing: compact tables keep their preferred width, while wider tables
shrink columns toward their minimum content width and wrap cell text. Wrapping
prefers whitespace and Unicode/CJK break opportunities, then splits an
otherwise unbreakable ordinary word at a grapheme boundary. Tabs in table cells
expand to four spaces for deterministic alignment.

Inline code and native-size formulas remain atomic table items. They are never
split, scaled or compressed, so either may force a table wider than the
available terminal width. A table with more columns than its borders and
minimum cell widths can accommodate may also exceed that boundary.

When the caller writes a visible prefix before rendering, set
`initial_cursor_column` to the cursor column after that prefix. The first
rendered row continues from that column without adding left padding again;
subsequent rows use `content_padding_left_columns`.

Call `morph_md_kitty_render` after each append. Stable blocks append at the current
cursor position. Set `options.preview` to receive a replacement ANSI rendering
of the mutable tail after every append, including words without a newline and
open code blocks or tables. The callback uses `options.user_data`. Empty text
clears the preview before stable bytes go to `options.write`; the host owns a
bounded, redrawable region and must keep it outside committed scrollback.
Without a preview callback, mutable input remains buffered until stable.

Previews contain no image transfers, cursor movement or media callbacks. Images
use text placeholders and formulas use text until their blocks become stable,
so preview updates never invoke an image loader or produce math bitmaps. Stable
snapshots are rebuilt only when a block commits; other updates render the tail
alone. Resizing refreshes the preview without rewriting committed rows.
`morph_md_kitty_clear` remains available for an explicit destructive reset; the
next render paints the accumulated snapshot again.

Incremental renders use synchronized output internally. Explicit
`morph_md_kitty_begin_frame` and `morph_md_kitty_end_frame` calls may still wrap
multiple SDK operations into one frame. Additional UI text can be composed
with `morph_md_kitty_write_text`.

### Terminal hyperlinks

Markdown links (including GFM autolinks) in paragraphs, lists and tables use
standard OSC 8 hyperlinks, independently of the Kitty graphics protocol.
Both the label and the displayed destination are clickable. Each wrapped text
piece closes its hyperlink before padding, table borders or the next line.
Relative file targets resolve against the process working directory; absolute
paths become `file:///...` targets. Spaces, non-ASCII bytes and control bytes
are percent-encoded. URI schemes such as `https:`, `file:` and `mailto:` are
preserved. Plain text that is not parsed as a Markdown link is unchanged.

Hosts with their own workspaces can pass an absolute filesystem directory in
`options.link_base_directory`. Relative link destinations then resolve against
that directory rather than the process directory. The renderer copies the
parameter at creation and never calls `chdir`. Paragraphs, inline flow, tables
and image captions share this rule. NULL or an empty string preserves the
process-directory default; explicit URI schemes and absolute paths are unchanged.

OSC 8 is supported by modern Kitty, iTerm2, WezTerm, Ghostty, Windows Terminal,
VTE terminals (such as GNOME Terminal), VS Code's integrated terminal and Warp.
The terminal chooses the click gesture and opening application: for example,
iTerm2 uses Command-click; WezTerm permits configurable mouse bindings. File
links may follow editor/semantic-history rules rather than the OS association.
The renderer does not launch an application while printing a document.

Older terminals without OSC 8 support still show `label (destination)`;
clickability then depends on their own URL/path detection. A terminal that does
not implement hyperlinks cannot gain mouse support from escape sequences alone.
Inside tmux, hyperlink forwarding may require
`set -sa terminal-features ",*:hyperlinks"` and a recent tmux version.

Protocol and terminal references:
- https://iterm2.com/feature-reporting/Hyperlinks_in_Terminal_Emulators.html
- https://wezterm.org/recipes/hyperlinks.html
- https://code.visualstudio.com/updates/v1_89#_expanded-ansi-hyperlink-support
- https://docs.warp.dev/terminal/more-features/files-and-links
