#include "morph_markdown_kitty.h"
#include "morph_kitty_protocol.h"
#include "base/md_array.h"
#include "base/md_buf.h"
#include "base/md_strmap.h"
#include "base/md_error.h"
#include "base/md_table_layout.h"
#include "base/md_width.h"
#include "md_highlight.h"
#include "md_math_ext.h"

#include <cmark-gfm.h>
#include <cmark-gfm-core-extensions.h>
#include <mathjax.h>

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

enum table_item_kind {
	TABLE_ITEM_TEXT,
	TABLE_ITEM_CODE,
	TABLE_ITEM_MATH,
	TABLE_ITEM_IMAGE,
	TABLE_ITEM_BREAK
};

enum inline_attribute {
	INLINE_BOLD = 1u,
	INLINE_ITALIC = 2u,
	INLINE_STRIKE = 4u
};

struct table_inline_item {
	enum table_item_kind kind;
	unsigned int attributes;
	char *text;
	char *link;
	unsigned int width;
	unsigned int image_id;
	int rows;
	mjx_style style;
};

struct table_line_piece {
	enum table_item_kind kind;
	unsigned int attributes;
	struct md_buf text;
	const char *link;
	struct table_inline_item *item;
};

struct table_cell_line {
	struct md_array pieces;
	unsigned int width;
	int height;
};

struct table_cell_text {
	struct md_array items;
	struct md_array lines;
	unsigned int min_width;
	unsigned int preferred_width;
	int height;
};

struct table_row_text {
	struct md_array cells;
};

struct list_state {
	cmark_list_type type;
	int next_number;
};

struct media_ref {
	char *type;
	char *path;
	size_t output_offset;
};

#define MEDIA_MARKER_SIZE 1u

struct morph_md_kitty {
	struct morph_md_kitty_options options;
	struct md_buf markdown;
	struct md_buf frame_output;
	struct md_buf snapshot_output;
	struct md_buf preview_output;
	struct md_array lists;
	struct md_array media;
	struct md_array images;
	struct md_strmap image_paths;
	mjx_ctx *math;
	const char *inline_prefix;
	const char *active_link;
	int link_open;
	unsigned int viewport_columns;
	unsigned int viewport_rows;
	unsigned int content_column;
	size_t committed_source_len;
	size_t emitted_rows;
	size_t stable_source_len;
	size_t preview_source_len;
	unsigned int stable_columns;
	unsigned int preview_columns;
	int line_started;
	int wrap_suppression;
	int item_depth;
	int frame_depth;
	int finalized;
	int capturing_snapshot;
	int previewing;
};

struct terminal_cell_size {
	double width;
	double height;
};

static int stdout_write(const char *bytes, size_t len, void *user_data)
{
	(void)user_data;
	return fwrite(bytes, 1u, len, stdout) == len ? MD_OK : -EIO;
}

static int renderer_write(struct morph_md_kitty *renderer,
			  const char *bytes, size_t len)
{
	if (len == 0u)
		return MD_OK;
	if (renderer->capturing_snapshot)
		return md_buf_append(&renderer->snapshot_output, bytes, len);
	if (renderer->frame_depth > 0)
		return md_buf_append(&renderer->frame_output, bytes, len);
	return renderer->options.write(bytes, len, renderer->options.user_data);
}

static int renderer_control_puts(struct morph_md_kitty *renderer,
				 const char *text);
static int renderer_control_printf(struct morph_md_kitty *renderer,
				   const char *format, ...);
static unsigned int image_available_columns(
	const struct morph_md_kitty *renderer);
static int contains_math(cmark_node *node);

static int placeholder_write(const char *bytes, size_t len, void *user_data)
{
	return renderer_write(user_data, bytes, len);
}

static int render_placeholder_row(struct morph_md_kitty *renderer,
				  unsigned int image_id,
				  unsigned int row,
				  unsigned int columns)
{
	int rc;

	/*
	 * DECSC/DECRC restores the caller's active SGR attributes as well as the
	 * cursor. Move right explicitly after restoring so placeholder colors do
	 * not leak into surrounding Markdown.
	 */
	rc = renderer_control_puts(renderer, "\0337");
	if (rc == MD_OK)
		rc = morph_kitty_write_placeholder_row(
			placeholder_write, renderer, image_id, row, columns);
	if (rc == MD_OK)
		rc = renderer_control_puts(renderer, "\0338");
	if (rc == MD_OK)
		rc = renderer_control_printf(renderer, "\033[%uC", columns);
	if (rc == MD_OK)
		renderer->content_column += columns;
	return rc;
}

static int is_video_path(const char *path)
{
	static const char *const extensions[] = {
		".mp4", ".mov", ".avi", ".mkv", ".m4v", ".webm", ".mpeg"
	};
	const char *end;
	size_t path_len;
	size_t i;

	if (!path)
		return 0;
	end = strpbrk(path, "?#");
	path_len = end ? (size_t)(end - path) : strlen(path);
	for (i = 0u; i < sizeof(extensions) / sizeof(extensions[0]); i++) {
		size_t extension_len = strlen(extensions[i]);

		if (path_len >= extension_len &&
		    strcasecmp(path + path_len - extension_len,
			       extensions[i]) == 0)
			return 1;
	}
	return 0;
}

static int collect_media(struct morph_md_kitty *renderer,
			 const char *type, const char *url)
{
	struct media_ref *media;
	const char *path;
	static const char marker[MEDIA_MARKER_SIZE] = {'\0'};

	if (renderer->previewing || !renderer->options.media || !url || !url[0])
		return MD_OK;
	path = strncmp(url, "file://", 7u) == 0 ? url + 7 : url;
	media = md_array_push(&renderer->media);
	if (!media)
		return MD_ERR_NOMEM;
	memset(media, 0, sizeof(*media));
	media->type = strdup(type);
	media->path = strdup(path);
	if (!media->type || !media->path)
		return MD_ERR_NOMEM;
	media->output_offset = renderer->snapshot_output.len;
	return md_buf_append(&renderer->snapshot_output,
			     marker, sizeof(marker));
}

static void clear_media(struct morph_md_kitty *renderer)
{
	size_t i;

	for (i = 0u; i < renderer->media.len; i++) {
		struct media_ref *media = md_array_get(&renderer->media, i);

		free(media->type);
		free(media->path);
	}
	renderer->media.len = 0u;
}

static unsigned int terminal_column_count(int fd)
{
	struct winsize ws;

	memset(&ws, 0, sizeof(ws));
	if (fd >= 0 && ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
		return ws.ws_col;
	return 80u;
}

static unsigned int terminal_row_count(int fd)
{
	struct winsize ws;

	memset(&ws, 0, sizeof(ws));
	if (fd >= 0 && ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0)
		return ws.ws_row;
	return 24u;
}

static unsigned int content_right_edge(
	const struct morph_md_kitty *renderer)
{
	unsigned int right;
	unsigned int left;

	left = renderer->options.content_padding_left_columns;
	right = renderer->options.content_padding_right_columns;
	if (renderer->viewport_columns > right + left)
		return renderer->viewport_columns - right;
	return left + 1u;
}

static int renderer_link_begin(struct morph_md_kitty *renderer, const char *target)
{
	int rc;

	renderer->active_link = target;
	if (!renderer->line_started)
		return MD_OK;
	rc = renderer_control_printf(renderer, "\033]8;;%s\033\\", target);
	if (rc == MD_OK) {
		renderer->active_link = target;
		renderer->link_open = 1;
	}
	return rc;
}

static int renderer_link_end(struct morph_md_kitty *renderer)
{
	int rc = renderer->link_open ?
		renderer_control_puts(renderer, "\033]8;;\033\\") : MD_OK;
	renderer->active_link = NULL;
	renderer->link_open = 0;
	return rc;
}

static int renderer_start_content_line(struct morph_md_kitty *renderer)
{
	unsigned int i;
	int rc = MD_OK;

	if (renderer->line_started)
		return MD_OK;
	for (i = 0u;
	     rc == MD_OK && i < renderer->options.content_padding_left_columns;
	     i++)
		rc = renderer_write(renderer, " ", 1u);
	if (rc == MD_OK) {
		renderer->content_column =
			renderer->options.content_padding_left_columns;
		renderer->line_started = 1;
		if (renderer->active_link && !renderer->link_open)
			rc = renderer_link_begin(renderer, renderer->active_link);
	}
	return rc;
}

static int renderer_newline(struct morph_md_kitty *renderer)
{
	int rc;

	rc = renderer->link_open ?
		renderer_control_puts(renderer, "\033]8;;\033\\") : MD_OK;
	renderer->link_open = 0;
	if (rc == MD_OK)
		rc = renderer_write(renderer, "\n", 1u);
	if (rc == MD_OK) {
		renderer->content_column = 0u;
		renderer->line_started = 0;
	}
	return rc;
}

static int renderer_prepare_width(struct morph_md_kitty *renderer,
				  unsigned int width)
{
	int rc;

	if (renderer->wrap_suppression == 0 && renderer->line_started &&
	    renderer->content_column + width >
		    content_right_edge(renderer)) {
		rc = renderer_newline(renderer);
		if (rc != MD_OK)
			return rc;
	}
	return renderer_start_content_line(renderer);
}

static int renderer_visible_write(struct morph_md_kitty *renderer,
				  const char *bytes, size_t len)
{
	size_t offset = 0u;
	size_t token_len;
	size_t token_offset;
	size_t step;
	unsigned int available;
	unsigned int token_width;
	int width;
	int rc;

	while (offset < len) {
		if (bytes[offset] == '\n') {
			rc = renderer_newline(renderer);
			offset++;
			if (rc != MD_OK)
				return rc;
			continue;
		}
		token_len = 0u;
		while (offset + token_len < len &&
		       bytes[offset + token_len] != '\n' &&
		       bytes[offset + token_len] != ' ' &&
		       bytes[offset + token_len] != '\t')
			token_len++;
		if (token_len > 0u) {
			token_width = (unsigned int)md_utf8_display_width_n(
				bytes + offset, token_len);
			available = content_right_edge(renderer) -
				renderer->options.content_padding_left_columns;
			if (renderer->wrap_suppression == 0 &&
			    renderer->line_started &&
			    token_width <= available &&
			    renderer->content_column + token_width >
				    content_right_edge(renderer)) {
				rc = renderer_newline(renderer);
				if (rc != MD_OK)
					return rc;
			}
			token_offset = 0u;
			while (token_offset < token_len) {
				step = md_utf8_grapheme_len(
					bytes + offset + token_offset,
					token_len - token_offset);
				width = md_utf8_display_width_n(
					bytes + offset + token_offset, step);
				rc = renderer_prepare_width(
					renderer, (unsigned int)width);
				if (rc == MD_OK)
					rc = renderer_write(
						renderer,
						bytes + offset + token_offset,
						step);
				if (rc != MD_OK)
					return rc;
				renderer->content_column +=
					(unsigned int)width;
				token_offset += step;
			}
			offset += token_len;
			continue;
		}
		step = md_utf8_grapheme_len(bytes + offset, len - offset);
		width = md_utf8_display_width_n(bytes + offset, step);
		if (renderer->wrap_suppression == 0 &&
		    renderer->line_started &&
		    renderer->content_column + (unsigned int)width >
			    content_right_edge(renderer)) {
			rc = renderer_newline(renderer);
			if (rc != MD_OK)
				return rc;
			if (bytes[offset] == ' ') {
				offset += step;
				continue;
			}
		}
		rc = renderer_start_content_line(renderer);
		if (rc == MD_OK)
			rc = renderer_write(renderer, bytes + offset, step);
		if (rc != MD_OK)
			return rc;
		renderer->content_column += (unsigned int)width;
		offset += step;
	}
	return MD_OK;
}

static int renderer_puts(struct morph_md_kitty *renderer, const char *text)
{
	return renderer_visible_write(renderer, text, strlen(text));
}

static int renderer_putc(struct morph_md_kitty *renderer, char value)
{
	return renderer_visible_write(renderer, &value, 1u);
}

static int renderer_printf(struct morph_md_kitty *renderer,
			   const char *format, ...)
{
	struct md_buf output;
	va_list args;
	va_list copy;
	int length;
	int rc;

	va_start(args, format);
	va_copy(copy, args);
	length = vsnprintf(NULL, 0u, format, copy);
	va_end(copy);
	if (length < 0) {
		va_end(args);
		return -EIO;
	}
	md_buf_init(&output);
	rc = md_buf_reserve(&output, (size_t)length + 1u);
	if (rc == MD_OK) {
		(void)vsnprintf(output.data, (size_t)length + 1u, format, args);
		output.len = (size_t)length;
		rc = renderer_visible_write(renderer, output.data, output.len);
	}
	md_buf_cleanup(&output);
	va_end(args);
	return rc;
}

static int renderer_control_puts(struct morph_md_kitty *renderer,
				 const char *text)
{
	return renderer_write(renderer, text, strlen(text));
}

static int renderer_control_printf(struct morph_md_kitty *renderer,
				   const char *format, ...)
{
	struct md_buf output;
	va_list args;
	int rc;

	md_buf_init(&output);
	va_start(args, format);
	rc = md_buf_vprintf(&output, format, args);
	va_end(args);
	if (rc == MD_OK)
		rc = renderer_write(renderer, output.data, output.len);
	md_buf_cleanup(&output);
	return rc;
}

static struct terminal_cell_size terminal_cell_size(const struct morph_md_kitty *renderer)
{
	struct winsize ws;
	struct terminal_cell_size size = { 9.0, 18.0 };

	memset(&ws, 0, sizeof(ws));
	if (renderer->options.terminal_fd >= 0 &&
	    ioctl(renderer->options.terminal_fd, TIOCGWINSZ, &ws) == 0) {
		if (ws.ws_col > 0 && ws.ws_xpixel > 0)
			size.width = (double)ws.ws_xpixel / (double)ws.ws_col;
		if (ws.ws_row > 0 && ws.ws_ypixel > 0)
			size.height = (double)ws.ws_ypixel / (double)ws.ws_row;
	}
	if (renderer->options.cell_pixel_width > 0u)
		size.width = renderer->options.cell_pixel_width;

	if (renderer->options.cell_pixel_height > 0u)
		size.height = renderer->options.cell_pixel_height;

	return size;
}

static void attach_extension(cmark_parser *parser, const char *name)
{
	cmark_syntax_extension *extension;

	extension = cmark_find_syntax_extension(name);
	if (extension)
		cmark_parser_attach_syntax_extension(parser, extension);
}

static cmark_node *parse_markdown(const char *md, size_t len,
				  int enable_gfm, int enable_math)
{
	cmark_parser *parser;
	cmark_syntax_extension *math;
	cmark_node *doc;

	cmark_gfm_core_extensions_ensure_registered();
	parser = cmark_parser_new(CMARK_OPT_DEFAULT);
	if (!parser)
		return NULL;
	if (enable_gfm) {
		attach_extension(parser, "table");
		attach_extension(parser, "strikethrough");
		attach_extension(parser, "autolink");
		attach_extension(parser, "tagfilter");
		attach_extension(parser, "tasklist");
		attach_extension(parser, "footnotes");
	}
	if (enable_math) {
		math = morph_md_create_math_extension();
		if (math)
			cmark_parser_attach_syntax_extension(parser, math);
	}
	cmark_parser_feed(parser, md ? md : "", len);
	doc = cmark_parser_finish(parser);
	cmark_parser_free(parser);
	return doc;
}

static int is_math_start(const char *text, size_t len, size_t i,
			 size_t *open_len, const char **close,
			 size_t *close_len, mjx_style *style)
{
	if (i + 1u < len && text[i] == '$' && text[i + 1u] == '$') {
		*open_len = 2u;
		*close = "$$";
		*close_len = 2u;
		*style = MJX_STYLE_DISPLAY;
		return 1;
	}
	if (i + 1u < len && text[i] == '\\' && text[i + 1u] == '[') {
		*open_len = 2u;
		*close = "\\]";
		*close_len = 2u;
		*style = MJX_STYLE_DISPLAY;
		return 1;
	}
	if (i + 1u < len && text[i] == '\\' && text[i + 1u] == '(') {
		*open_len = 2u;
		*close = "\\)";
		*close_len = 2u;
		*style = MJX_STYLE_INLINE;
		return 1;
	}
	if (text[i] == '$') {
		*open_len = 1u;
		*close = "$";
		*close_len = 1u;
		*style = MJX_STYLE_INLINE;
		return 1;
	}
	return 0;
}

static size_t find_close(const char *text, size_t len, size_t start,
			 const char *close, size_t close_len)
{
	size_t i;

	for (i = start; i + close_len <= len; i++) {
		if (text[i] == '\\' && close[0] == '$')
			continue;
		if (memcmp(text + i, close, close_len) == 0)
			return i;
	}
	return len;
}

static const char kitty_base64[] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t base64_encode(const unsigned char *input, size_t input_len,
			    char *output)
{
	size_t input_pos = 0u;
	size_t output_pos = 0u;
	unsigned int a;
	unsigned int b;
	unsigned int c;
	unsigned int triple;

	while (input_pos < input_len) {
		a = input_pos < input_len ? input[input_pos++] : 0u;
		b = input_pos < input_len ? input[input_pos++] : 0u;
		c = input_pos < input_len ? input[input_pos++] : 0u;
		triple = (a << 16u) | (b << 8u) | c;
		output[output_pos++] = kitty_base64[(triple >> 18u) & 0x3fu];
		output[output_pos++] = kitty_base64[(triple >> 12u) & 0x3fu];
		output[output_pos++] = kitty_base64[(triple >> 6u) & 0x3fu];
		output[output_pos++] = kitty_base64[triple & 0x3fu];
	}
	if (input_len % 3u == 1u) {
		output[output_pos - 2u] = '=';
		output[output_pos - 1u] = '=';
	} else if (input_len % 3u == 2u) {
		output[output_pos - 1u] = '=';
	}
	return output_pos;
}

static unsigned char *copy_rgba_pixels(const mjx_buf *buffer,
				      unsigned int width, unsigned int height,
				      int align_bottom, size_t *byte_count)
{
	const uint32_t *pixels;
	unsigned char *rgba;
	size_t pixel_count;
	size_t source;
	size_t target;
	unsigned int x;
	unsigned int y;
	unsigned int left = (width - mjx_buf_width(buffer)) / 2u;
	unsigned int top = (height - mjx_buf_height(buffer)) / 2u;
	uint32_t pixel;

	pixel_count = (size_t)width * height;
	if (width < mjx_buf_width(buffer) || height < mjx_buf_height(buffer) ||
	    pixel_count > SIZE_MAX / 4u || pixel_count > 16777216u)
		return NULL;

	*byte_count = pixel_count * 4u;
	if (align_bottom)
		top = height - mjx_buf_height(buffer);

	rgba = calloc(*byte_count ? *byte_count : 1u, 1u);
	if (!rgba)
		return NULL;
	pixels = mjx_buf_pixels(buffer);
	for (y = 0u; y < mjx_buf_height(buffer); y++) {
		for (x = 0u; x < mjx_buf_width(buffer); x++) {
			source = (size_t)y * mjx_buf_width(buffer) + x;
			target = ((size_t)(y + top) * width + x + left) * 4u;
			pixel = pixels[source];
			rgba[target] = (unsigned char)(pixel >> 24u);
			rgba[target + 1u] = (unsigned char)(pixel >> 16u);
			rgba[target + 2u] = (unsigned char)(pixel >> 8u);
			rgba[target + 3u] = (unsigned char)pixel;
		}
	}
	return rgba;
}

static int send_kitty_rgba(struct morph_md_kitty *renderer,
			   const mjx_buf *buffer,
			   unsigned int columns,
			   unsigned int rows,
			   int align_text,
			   unsigned int *image_id)
{
	const size_t raw_chunk_size = 3072u;
	unsigned char *rgba;
	char encoded[4096];
	size_t byte_count;
	size_t offset = 0u;
	size_t chunk_size;
	size_t encoded_len;
	int more;
	int rc;
	struct terminal_cell_size cell = terminal_cell_size(renderer);
	unsigned int width = (unsigned int)((double)columns * cell.width + 0.5);
	unsigned int height = (unsigned int)((double)rows * cell.height + 0.5);

	if (width < mjx_buf_width(buffer))
		width = mjx_buf_width(buffer);

	if (height < mjx_buf_height(buffer))
		height = mjx_buf_height(buffer);

	rgba = copy_rgba_pixels(buffer, width, height,
				align_text && rows % 2u == 0u, &byte_count);
	if (!rgba)
		return MD_ERR_NOMEM;
	*image_id = morph_kitty_image_id_new();
	rc = MD_OK;
	while (offset < byte_count) {
		chunk_size = byte_count - offset;
		if (chunk_size > raw_chunk_size)
			chunk_size = raw_chunk_size;
		more = offset + chunk_size < byte_count;
		if (offset == 0u) {
			rc = renderer_control_printf(
				renderer,
				"\033_Ga=T,f=32,s=%u,v=%u,i=%u,U=1,"
				"q=2,c=%u,r=%u,m=%d;",
				width, height,
				*image_id, columns, rows, more);
		} else {
			rc = renderer_control_printf(renderer, "\033_Gm=%d;", more);
		}
		encoded_len = base64_encode(rgba + offset, chunk_size, encoded);
		if (rc == MD_OK)
			rc = renderer_write(renderer, encoded, encoded_len);
		if (rc == MD_OK)
			rc = renderer_control_puts(renderer, "\033\\");
		if (rc != MD_OK)
			break;
		offset += chunk_size;
	}
	free(rgba);
	return rc;
}

struct png_dimensions {
	unsigned int width;
	unsigned int height;
};

static void fit_placeholder_dimensions(unsigned int *columns,
				       unsigned int *rows,
				       unsigned int max_columns)
{
	double scale = 1.0;
	double column_scale;
	double row_scale;

	if (max_columns == 0u ||
	    max_columns > MORPH_KITTY_PLACEHOLDER_LIMIT)
		max_columns = MORPH_KITTY_PLACEHOLDER_LIMIT;
	if (*columns > max_columns) {
		column_scale = (double)max_columns / *columns;
		if (column_scale < scale)
			scale = column_scale;
	}
	if (*rows > MORPH_KITTY_PLACEHOLDER_LIMIT) {
		row_scale = (double)MORPH_KITTY_PLACEHOLDER_LIMIT / *rows;
		if (row_scale < scale)
			scale = row_scale;
	}
	if (scale < 1.0) {
		*columns = (unsigned int)((double)*columns * scale + 0.999999);
		*rows = (unsigned int)((double)*rows * scale + 0.999999);
	}
	if (*columns == 0u)
		*columns = 1u;
	if (*rows == 0u)
		*rows = 1u;
}

static unsigned int png_u32(const unsigned char *bytes)
{
	return ((unsigned int)bytes[0] << 24u) |
	       ((unsigned int)bytes[1] << 16u) |
	       ((unsigned int)bytes[2] << 8u) |
	       (unsigned int)bytes[3];
}

static int read_png_dimensions(const char *path,
			       struct png_dimensions *dimensions)
{
	static const unsigned char signature[] = {
		0x89u, 'P', 'N', 'G', '\r', '\n', 0x1au, '\n'
	};
	unsigned char header[24];
	struct stat info;
	FILE *file;
	size_t count;

	if (!path || !dimensions || stat(path, &info) != 0 ||
	    !S_ISREG(info.st_mode))
		return MD_ERR_INVALID;
	file = fopen(path, "rb");
	if (!file)
		return -errno;
	count = fread(header, 1u, sizeof(header), file);
	fclose(file);
	if (count != sizeof(header) ||
	    memcmp(header, signature, sizeof(signature)) != 0 ||
	    memcmp(header + 12u, "IHDR", 4u) != 0)
		return MD_ERR_PARSE;
	dimensions->width = png_u32(header + 16u);
	dimensions->height = png_u32(header + 20u);
	return dimensions->width && dimensions->height ?
		MD_OK : MD_ERR_PARSE;
}

static char *local_image_path(struct morph_md_kitty *renderer, const char *url)
{
	const char *path;
	const char *suffix;
	size_t len;
	char *copy;

	if (renderer->previewing || !url || !url[0])
		return NULL;
	if (renderer->options.load_image) {
		char **image;

		if (md_strmap_contains(&renderer->image_paths, url)) {
			path = md_strmap_get(&renderer->image_paths, url);
			return path ? strdup(path) : NULL;
		}
		if (md_strmap_set(&renderer->image_paths, url, NULL) != MD_OK)
			return NULL;
		image = md_array_push(&renderer->images);
		if (!image)
			return NULL;
		*image = NULL;
		(void)renderer->options.load_image(url, image,
					 renderer->options.image_user_data);
		(void)md_strmap_set(&renderer->image_paths, url, *image);
		return *image ? strdup(*image) : NULL;
	}
	if (strncmp(url, "file://", 7u) == 0)
		path = url + 7u;
	else if (!strstr(url, "://"))
		path = url;
	else
		return NULL;
	suffix = strpbrk(path, "?#");
	len = suffix ? (size_t)(suffix - path) : strlen(path);
	copy = malloc(len + 1u);
	if (!copy)
		return NULL;
	memcpy(copy, path, len);
	copy[len] = '\0';
	return copy;
}

static void png_cell_dimensions(struct morph_md_kitty *renderer,
				const struct png_dimensions *pixels,
				unsigned int max_columns,
				unsigned int *columns,
				unsigned int *rows)
{
	struct terminal_cell_size cell = terminal_cell_size(renderer);
	double column_count = (double)pixels->width / cell.width;
	double row_count = (double)pixels->height / cell.height;
	unsigned int native_columns = (unsigned int)column_count;
	unsigned int native_rows = (unsigned int)row_count;

	if ((double)native_columns < column_count)
		native_columns++;
	if ((double)native_rows < row_count)
		native_rows++;
	native_columns = native_columns ? native_columns : 1u;
	native_rows = native_rows ? native_rows : 1u;
	if (max_columns > 0u && native_columns > max_columns) {
		uint64_t scaled = (uint64_t)native_rows * max_columns;

		*columns = max_columns;
		*rows = (unsigned int)((scaled + native_columns - 1u) /
				      native_columns);
	} else {
		*columns = native_columns;
		*rows = native_rows;
	}
	fit_placeholder_dimensions(columns, rows, max_columns);
}

static int send_kitty_png_file(struct morph_md_kitty *renderer,
			       const char *path, unsigned int columns,
			       unsigned int rows, unsigned int *image_id)
{
	const size_t raw_chunk_size = 3072u;
	struct stat info;
	unsigned char raw[3072];
	char encoded[4096];
	FILE *file;
	size_t remaining;
	size_t chunk_size;
	size_t encoded_len;
	int first = 1;
	int more;
	int rc = MD_OK;

	if (stat(path, &info) != 0 || !S_ISREG(info.st_mode) ||
	    info.st_size <= 0)
		return MD_ERR_INVALID;
	file = fopen(path, "rb");
	if (!file)
		return -errno;
	*image_id = morph_kitty_image_id_new();
	remaining = (size_t)info.st_size;
	while (remaining > 0u && rc == MD_OK) {
		chunk_size = remaining < raw_chunk_size ?
			remaining : raw_chunk_size;
		if (fread(raw, 1u, chunk_size, file) != chunk_size) {
			rc = -EIO;
			break;
		}
		remaining -= chunk_size;
		more = remaining > 0u;
		if (first) {
			rc = renderer_control_printf(
				renderer,
				"\033_Ga=T,f=100,i=%u,U=1,q=2,"
				"c=%u,r=%u,m=%d;",
				*image_id, columns, rows, more);
			first = 0;
		} else {
			rc = renderer_control_printf(renderer, "\033_Gm=%d;",
						     more);
		}
		encoded_len = base64_encode(raw, chunk_size, encoded);
		if (rc == MD_OK)
			rc = renderer_write(renderer, encoded, encoded_len);
		if (rc == MD_OK)
			rc = renderer_control_puts(renderer, "\033\\");
	}
	fclose(file);
	return rc;
}

static int render_png_placement(struct morph_md_kitty *renderer,
				const char *path, unsigned int columns,
				unsigned int rows)
{
	unsigned int image_id;
	unsigned int row;
	int rc;

	rc = send_kitty_png_file(
		renderer, path, columns, rows, &image_id);
	for (row = 0u; rc == MD_OK && row < rows; row++) {
		rc = renderer_start_content_line(renderer);
		if (rc == MD_OK)
			rc = render_placeholder_row(
				renderer, image_id, row, columns);
		if (rc == MD_OK && row + 1u < rows)
			rc = renderer_newline(renderer);
	}
	return rc;
}

static unsigned int formula_columns(struct morph_md_kitty *renderer,
				    const mjx_buf *buffer)
{
	struct terminal_cell_size cell;
	unsigned int columns;

	cell = terminal_cell_size(renderer);
	columns = (unsigned int)((double)mjx_buf_width(buffer) / cell.width);
	if ((double)columns * cell.width < (double)mjx_buf_width(buffer))
		columns++;
	if (columns == 0u)
		columns = 1u;
	return columns;
}

static unsigned int formula_rows(struct morph_md_kitty *renderer,
				 const mjx_buf *buffer)
{
	struct terminal_cell_size cell;
	unsigned int rows;

	cell = terminal_cell_size(renderer);
	rows = (unsigned int)((double)mjx_buf_height(buffer) / cell.height);
	if ((double)rows * cell.height < (double)mjx_buf_height(buffer))
		rows++;
	return rows > 0u ? rows : 1u;
}

static mjx_buf *render_formula_buffer(struct morph_md_kitty *renderer,
				      const char *latex, size_t len,
				      mjx_style style)
{
	char *expr;
	mjx_buf *buffer;

	expr = malloc(len + 1u);
	if (!expr)
		return NULL;
	memcpy(expr, latex, len);
	expr[len] = '\0';
	buffer = mjx_render_latex(renderer->math, expr, style);
	free(expr);
	return buffer;
}

static int render_formula(struct morph_md_kitty *renderer,
			  const char *latex, size_t len, mjx_style style)
{
	mjx_buf *buf;
	unsigned int columns;
	unsigned int rows;
	unsigned int image_id;
	unsigned int row;
	int rc;

	if (renderer->previewing)
		return renderer_visible_write(renderer, latex, len);
	buf = render_formula_buffer(renderer, latex, len, style);
	if (!buf)
		return MD_ERR_PARSE;

	columns = formula_columns(renderer, buf);
	rows = formula_rows(renderer, buf);
	fit_placeholder_dimensions(&columns, &rows, 0u);
	if (rows > 1u && renderer->line_started &&
	    renderer->content_column >
		    renderer->options.content_padding_left_columns) {
		rc = renderer_newline(renderer);
	} else {
		rc = MD_OK;
	}
	if (rc == MD_OK)
		rc = renderer_prepare_width(renderer, columns);
	if (rc == MD_OK)
		rc = send_kitty_rgba(
			renderer, buf, columns, rows, style == MJX_STYLE_INLINE, &image_id);
	for (row = 0u; rc == MD_OK && row < rows; row++) {
		rc = renderer_start_content_line(renderer);
		if (rc == MD_OK)
			rc = render_placeholder_row(
				renderer, image_id, row, columns);
		if (rc == MD_OK && row + 1u < rows)
			rc = renderer_newline(renderer);
	}
	mjx_buf_free(buf);
	return rc;
}

static int render_text_with_math(struct morph_md_kitty *renderer,
				 const char *text)
{
	size_t len;
	size_t i;
	size_t plain_start;
	size_t open_len;
	size_t close_len;
	size_t close_pos;
	const char *close;
	mjx_style style;
	int rc;

	len = strlen(text);
	i = 0u;
	plain_start = 0u;
	while (i < len) {
		if (!((renderer->options.features & MORPH_MD_FEATURE_MATH) != 0u) ||
		    !is_math_start(text, len, i, &open_len, &close,
				   &close_len, &style)) {
			i += md_utf8_grapheme_len(text + i, len - i);
			continue;
		}
		close_pos = find_close(text, len, i + open_len, close, close_len);
		if (close_pos >= len) {
			i += md_utf8_grapheme_len(text + i, len - i);
			continue;
		}
		rc = renderer_visible_write(renderer, text + plain_start,
					    i - plain_start);
		if (rc != MD_OK)
			return rc;
		if (style == MJX_STYLE_DISPLAY)
			if (renderer_putc(renderer, '\n') != MD_OK)
				return -EIO;
		rc = render_formula(renderer, text + i + open_len,
				    close_pos - i - open_len, style);
		if (rc != MD_OK)
			return rc;
		if (style == MJX_STYLE_DISPLAY)
			if (renderer_putc(renderer, '\n') != MD_OK)
				return -EIO;
		i = close_pos + close_len;
		plain_start = i;
	}
	return renderer_visible_write(renderer, text + plain_start,
				      len - plain_start);
}

static unsigned int image_available_columns(
	const struct morph_md_kitty *renderer)
{
	unsigned int left = renderer->options.content_padding_left_columns;
	unsigned int right = renderer->options.content_padding_right_columns;

	if (renderer->viewport_columns > left + right)
		return renderer->viewport_columns - left - right;
	return 1u;
}

static int render_image_fallback(struct morph_md_kitty *renderer,
				 const char *url)
{
	if (renderer->previewing)
		return renderer_printf(renderer, "[image: %s]", url ? url : "");
	if (renderer->options.media &&
	    (!renderer->options.load_image || is_video_path(url)))
		return collect_media(renderer,
			is_video_path(url) ? "video" : "image", url);
	return renderer_printf(renderer, renderer->options.load_image ?
		"[image unavailable: %s]" : "[image: %s]", url ? url : "");
}

static void fit_block_image_dimensions(struct morph_md_kitty *renderer,
				      unsigned int *columns,
				      unsigned int *rows)
{
	unsigned int max_columns = renderer->options.image_max_width_columns;
	unsigned int max_rows = renderer->options.image_max_height_rows;
	double scale = 1.0;

	if (max_columns > 0u && *columns > max_columns)
		scale = (double)max_columns / *columns;
	if (max_rows > 0u && *rows > max_rows &&
	    (double)max_rows / *rows < scale)
		scale = (double)max_rows / *rows;
	*columns = (unsigned int)((double)*columns * scale + 0.999999);
	*rows = (unsigned int)((double)*rows * scale + 0.999999);
}

static int append_image_alt(struct md_buf *alt, cmark_node *node)
{
	cmark_node *child;
	cmark_node_type type = cmark_node_get_type(node);
	const char *literal = cmark_node_get_literal(node);
	int rc;

	if ((type == CMARK_NODE_TEXT || type == CMARK_NODE_CODE) && literal)
		return md_buf_puts(alt, literal);
	if (type == CMARK_NODE_SOFTBREAK || type == CMARK_NODE_LINEBREAK)
		return md_buf_puts(alt, " ");
	for (child = cmark_node_first_child(node); child;
	     child = cmark_node_next(child)) {
		rc = append_image_alt(alt, child);
		if (rc != MD_OK)
			return rc;
	}
	return MD_OK;
}

static int append_link_target(struct md_buf *target, const char *text,
				    int is_url)
{
	const unsigned char *cursor = (const unsigned char *)text;
	int rc = MD_OK;

	for (; *cursor && rc == MD_OK; cursor++) {
		unsigned char byte = *cursor;
		int unreserved = (byte >= 'a' && byte <= 'z') ||
			(byte >= 'A' && byte <= 'Z') ||
			(byte >= '0' && byte <= '9') ||
			strchr("-._~/", byte) != NULL;

		if (unreserved || (is_url == 1 && strchr(":?#[]@!$&'()*+,;=%", byte)) ||
		    (is_url == 2 && byte == ':') ||
		    (is_url == 2 && byte == '%' && cursor[1] && cursor[2] &&
		     isxdigit(cursor[1]) && isxdigit(cursor[2])))
			rc = md_buf_append(target, (const char *)cursor, 1u);
		else
			rc = md_buf_printf(target, "%%%02X", (unsigned int)byte);
	}
	return rc;
}

static int terminal_link_target(struct morph_md_kitty *renderer,
				struct md_buf *target, const char *url)
{
	char directory[PATH_MAX];
	size_t scheme_len = strspn(url,
		"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+.-");
	int rc;

	if (((url[0] >= 'a' && url[0] <= 'z') ||
	     (url[0] >= 'A' && url[0] <= 'Z')) && url[scheme_len] == ':')
		return append_link_target(target, url, 1);
	rc = md_buf_puts(target, "file://");
	if (rc == MD_OK && url[0] != '/') {
		const char *base = renderer->options.link_base_directory;
		if (!base || !base[0]) {
			if (!getcwd(directory, sizeof(directory)))
				return -errno;
			base = directory;
		}
		rc = append_link_target(target, base, 0);
		if (rc == MD_OK && base[strlen(base) - 1u] != '/')
			rc = md_buf_puts(target, "/");
	}
	return rc == MD_OK ? append_link_target(target, url, 2) : rc;
}

static int render_image_caption(struct morph_md_kitty *renderer,
				cmark_node *node)
{
	const char *url = cmark_node_get_url(node);
	struct md_buf alt;
	struct md_buf target;
	int rc;
	int close_rc;

	if (!renderer->options.image_caption)
		return MD_OK;
	md_buf_init(&alt);
	md_buf_init(&target);
	rc = terminal_link_target(renderer, &target, url ? url : "");
	if (url && strncmp(url, "file://", 7u) == 0)
		url += 7u;
	if (rc == MD_OK)
		rc = append_image_alt(&alt, node);
	if (rc == MD_OK)
		rc = renderer_putc(renderer, '(');
	if (rc == MD_OK)
		rc = renderer_link_begin(renderer, target.data);
	if (rc == MD_OK) {
		rc = renderer_puts(renderer, url ? url : "");
		close_rc = renderer_link_end(renderer);
		if (rc == MD_OK)
			rc = close_rc;
	}
	if (rc == MD_OK && alt.len > 0u)
		rc = renderer_printf(renderer, " · %s", alt.data);
	if (rc == MD_OK)
		rc = renderer_puts(renderer, ")\n");
	md_buf_cleanup(&target);
	md_buf_cleanup(&alt);
	return rc;
}

static int render_image_node(struct morph_md_kitty *renderer,
			     cmark_node *node)
{
	const char *url = cmark_node_get_url(node);
	struct png_dimensions pixels;
	char *path;
	unsigned int columns;
	unsigned int rows;
	int rc;

	path = local_image_path(renderer, url);
	if (!path || read_png_dimensions(path, &pixels) != MD_OK) {
		free(path);
		return render_image_fallback(renderer, url);
	}
	png_cell_dimensions(renderer, &pixels,
			    image_available_columns(renderer), &columns, &rows);
	fit_block_image_dimensions(renderer, &columns, &rows);
	if (renderer->line_started &&
	    renderer->content_column >
		    renderer->options.content_padding_left_columns) {
		rc = renderer_newline(renderer);
	} else {
		rc = renderer_start_content_line(renderer);
	}
	if (rc == MD_OK)
		rc = render_png_placement(renderer, path, columns, rows);
	if (rc == MD_OK)
		rc = renderer_newline(renderer);
	if (rc == MD_OK)
		rc = render_image_caption(renderer, node);
	free(path);
	return rc;
}

static int render_node(struct morph_md_kitty *renderer, cmark_node *node);

static int render_children(struct morph_md_kitty *renderer, cmark_node *node)
{
	cmark_node *child;
	int rc;

	for (child = cmark_node_first_child(node); child;
	     child = cmark_node_next(child)) {
		rc = render_node(renderer, child);
		if (rc != MD_OK)
			return rc;
	}
	return MD_OK;
}

static int render_list(struct morph_md_kitty *renderer, cmark_node *node)
{
	struct list_state *state;
	cmark_node *item;
	int rc;

	state = md_array_push(&renderer->lists);
	if (!state)
		return MD_ERR_NOMEM;
	state->type = cmark_node_get_list_type(node);
	state->next_number = cmark_node_get_list_start(node);
	for (item = cmark_node_first_child(node); item; item = cmark_node_next(item)) {
		rc = render_node(renderer, item);
		if (rc != MD_OK) {
			md_array_pop(&renderer->lists);
			return rc;
		}
	}
	md_array_pop(&renderer->lists);
	return renderer->lists.len == 0u ? renderer_putc(renderer, '\n') : MD_OK;
}

static int append_list_indent(struct morph_md_kitty *renderer, struct md_buf *prefix)
{
	size_t i;
	int rc;

	for (i = 1u; i < renderer->lists.len; i++) {
		rc = md_buf_puts(prefix, "   ");
		if (rc != MD_OK)
			return rc;
	}
	return MD_OK;
}

static int append_list_prefix(struct morph_md_kitty *renderer, struct md_buf *prefix)
{
	static const char *const bullets[] = { "• ", "◦ ", "▪ " };
	struct list_state *state;
	int rc;

	rc = append_list_indent(renderer, prefix);
	if (rc != MD_OK)
		return rc;
	state = md_array_get(&renderer->lists, renderer->lists.len - 1u);
	if (state->type == CMARK_ORDERED_LIST)
		return md_buf_printf(prefix, "%d. ", state->next_number++);
	return md_buf_puts(prefix,
			     bullets[(renderer->lists.len - 1u) % 3u]);
}

static int append_task_prefix(struct morph_md_kitty *renderer, cmark_node *item,
			      struct md_buf *prefix)
{
	int rc;

	rc = append_list_indent(renderer, prefix);
	if (rc != MD_OK)
		return rc;
	if (cmark_gfm_extensions_get_tasklist_item_checked(item))
		return md_buf_puts(prefix, "☑ ");
	return md_buf_puts(prefix, "☐ ");
}

static int render_prefixed_item(struct morph_md_kitty *renderer, cmark_node *node,
				const char *prefix)
{
	cmark_node *first = cmark_node_first_child(node);
	const char *previous = renderer->inline_prefix;
	int deferred = first && cmark_node_get_type(first) == CMARK_NODE_PARAGRAPH &&
		contains_math(first);
	int rc = MD_OK;

	if (deferred)
		renderer->inline_prefix = prefix;
	else
		rc = renderer_puts(renderer, prefix);

	if (rc != MD_OK)
		return rc;

	renderer->item_depth++;
	rc = render_children(renderer, node);
	renderer->item_depth--;
	renderer->inline_prefix = previous;
	return rc;
}

static int render_item(struct morph_md_kitty *renderer, cmark_node *node)
{
	struct md_buf prefix;
	int rc;

	md_buf_init(&prefix);
	rc = append_list_prefix(renderer, &prefix);
	if (rc == MD_OK)
		rc = render_prefixed_item(renderer, node, prefix.data);

	md_buf_cleanup(&prefix);
	return rc;
}

static int render_task_item(struct morph_md_kitty *renderer, cmark_node *node)
{
	struct md_buf prefix;
	int rc;

	md_buf_init(&prefix);
	rc = append_task_prefix(renderer, node, &prefix);
	if (rc == MD_OK)
		rc = render_prefixed_item(renderer, node, prefix.data);

	md_buf_cleanup(&prefix);
	return rc;
}

static void table_line_cleanup(struct table_cell_line *line)
{
	struct table_line_piece *piece;
	size_t i;

	for (i = 0u; i < line->pieces.len; i++) {
		piece = md_array_get(&line->pieces, i);
		md_buf_cleanup(&piece->text);
	}
	md_array_cleanup(&line->pieces);
}

static void table_cell_cleanup(struct table_cell_text *cell)
{
	struct table_inline_item *item;
	struct table_cell_line *line;
	size_t i;

	for (i = 0u; i < cell->items.len; i++) {
		item = md_array_get(&cell->items, i);
		free(item->text);
		free(item->link);
	}
	for (i = 0u; i < cell->lines.len; i++) {
		line = md_array_get(&cell->lines, i);
		table_line_cleanup(line);
	}
	md_array_cleanup(&cell->items);
	md_array_cleanup(&cell->lines);
}

static void table_row_cleanup(struct table_row_text *row)
{
	struct table_cell_text *cell;
	size_t i;

	for (i = 0; i < row->cells.len; i++) {
		cell = md_array_get(&row->cells, i);
		table_cell_cleanup(cell);
	}
	md_array_cleanup(&row->cells);
}

static void table_rows_cleanup(struct md_array *rows)
{
	struct table_row_text *row;
	size_t i;

	for (i = 0; i < rows->len; i++) {
		row = md_array_get(rows, i);
		table_row_cleanup(row);
	}
	md_array_cleanup(rows);
}

static void table_cell_init(struct table_cell_text *cell)
{
	md_array_init(&cell->items, sizeof(struct table_inline_item));
	md_array_init(&cell->lines, sizeof(struct table_cell_line));
	cell->min_width = 1u;
	cell->preferred_width = 1u;
	cell->height = 1;
}

static int append_table_item(struct table_cell_text *cell,
			     enum table_item_kind kind, const char *text)
{
	struct table_inline_item *item;

	item = md_array_push(&cell->items);
	if (!item)
		return MD_ERR_NOMEM;
	memset(item, 0, sizeof(*item));
	item->kind = kind;
	item->rows = 1;
	if (text) {
		item->text = strdup(text);
		if (!item->text)
			return MD_ERR_NOMEM;
		item->width = (unsigned int)md_utf8_display_width(item->text);
	}
	return MD_OK;
}

static char *expand_table_tabs(const char *text)
{
	struct md_buf out;
	const char *cursor;
	int rc = MD_OK;

	md_buf_init(&out);
	for (cursor = text ? text : ""; rc == MD_OK && *cursor; cursor++) {
		if (*cursor == '\t')
			rc = md_buf_puts(&out, "    ");
		else
			rc = md_buf_append(&out, cursor, 1u);
	}
	if (rc != MD_OK) {
		md_buf_cleanup(&out);
		return NULL;
	}
	return md_buf_detach(&out);
}

static int append_table_text(struct table_cell_text *cell, const char *text)
{
	char *expanded;
	int rc;

	expanded = expand_table_tabs(text);
	if (!expanded)
		return MD_ERR_NOMEM;
	rc = append_table_item(cell, TABLE_ITEM_TEXT, expanded);
	free(expanded);
	return rc;
}

static int append_table_link_destination(struct table_cell_text *cell,
					 const char *url)
{
	struct md_buf text;
	int rc;

	if (!url || !url[0])
		return MD_OK;
	md_buf_init(&text);
	rc = md_buf_printf(&text, " (%s)", url);
	if (rc == MD_OK)
		rc = append_table_text(cell, text.data);
	md_buf_cleanup(&text);
	return rc;
}

/* Link metadata stays outside visible text so wrapping measures only glyphs. */
static int set_item_links(struct morph_md_kitty *renderer,
			  struct table_cell_text *cell, size_t first,
			  const char *url)
{
	struct md_buf target;
	size_t i;
	int rc;

	if (!url || !url[0])
		return MD_OK;
	md_buf_init(&target);
	rc = terminal_link_target(renderer, &target, url);
	for (i = first; rc == MD_OK && i < cell->items.len; i++) {
		struct table_inline_item *item = md_array_get(&cell->items, i);
		free(item->link);
		item->link = strdup(target.data);
		if (!item->link)
			rc = MD_ERR_NOMEM;
	}
	md_buf_cleanup(&target);
	return rc;
}

static int append_table_math(struct morph_md_kitty *renderer,
			     struct table_cell_text *cell, cmark_node *node)
{
	struct table_inline_item *item;
	const char *literal = morph_md_math_literal(node);
	mjx_buf *buffer;

	if (renderer->previewing)
		return append_table_text(cell, literal ? literal : "");
	item = md_array_push(&cell->items);
	if (!item)
		return MD_ERR_NOMEM;
	memset(item, 0, sizeof(*item));
	item->kind = TABLE_ITEM_MATH;
	item->style = cmark_node_get_type(node) == MORPH_MD_NODE_MATH_BLOCK ?
		MJX_STYLE_DISPLAY : MJX_STYLE_INLINE;
	item->text = strdup(literal ? literal : "");
	if (!item->text)
		return MD_ERR_NOMEM;
	buffer = render_formula_buffer(renderer, item->text, strlen(item->text),
				       item->style);
	if (!buffer)
		return MD_ERR_PARSE;
	item->width = formula_columns(renderer, buffer);
	item->rows = (int)formula_rows(renderer, buffer);
	{
		unsigned int rows = (unsigned int)item->rows;

		fit_placeholder_dimensions(&item->width, &rows, 0u);
		item->rows = (int)rows;
	}
	mjx_buf_free(buffer);
	return MD_OK;
}

static int append_table_image_fallback(struct morph_md_kitty *renderer,
				       struct table_cell_text *cell,
				       const char *url)
{
	struct md_buf placeholder;
	int rc;

	rc = MD_OK;
	if (!renderer->options.load_image || is_video_path(url))
		rc = collect_media(renderer,
			is_video_path(url) ? "video" : "image", url);
	if (rc != MD_OK)
		return rc;
	md_buf_init(&placeholder);
	rc = md_buf_printf(&placeholder, renderer->options.load_image && !renderer->previewing ?
		"[image unavailable: %s]" : "[image: %s]", url ? url : "");
	if (rc == MD_OK)
		rc = append_table_text(cell, placeholder.data);
	md_buf_cleanup(&placeholder);
	return rc;
}

static int append_table_image(struct morph_md_kitty *renderer,
			      struct table_cell_text *cell, cmark_node *node)
{
	const char *url = cmark_node_get_url(node);
	struct table_inline_item *item;
	struct png_dimensions pixels;
	char *path = local_image_path(renderer, url);
	unsigned int columns;
	unsigned int rows;

	if (!path || read_png_dimensions(path, &pixels) != MD_OK) {
		free(path);
		return append_table_image_fallback(renderer, cell, url);
	}
	item = md_array_push(&cell->items);
	if (!item) {
		free(path);
		return MD_ERR_NOMEM;
	}
	memset(item, 0, sizeof(*item));
	item->kind = TABLE_ITEM_IMAGE;
	item->text = path;
	png_cell_dimensions(renderer, &pixels, 0u, &columns, &rows);
	item->width = columns;
	item->rows = (int)rows;
	return MD_OK;
}

static int collect_cell_items(struct morph_md_kitty *renderer,
			      cmark_node *node, struct table_cell_text *cell)
{
	cmark_node *child;
	const char *literal;
	cmark_node_type type = cmark_node_get_type(node);
	size_t first = cell->items.len;
	int rc;

	if (type == MORPH_MD_NODE_MATH_INLINE ||
	    type == MORPH_MD_NODE_MATH_BLOCK)
		return append_table_math(renderer, cell, node);
	if (type == CMARK_NODE_IMAGE)
		return append_table_image(renderer, cell, node);
	literal = cmark_node_get_literal(node);
	if (type == CMARK_NODE_TEXT)
		return append_table_text(cell, literal ? literal : "");
	if (type == CMARK_NODE_CODE)
		return append_table_item(cell, TABLE_ITEM_CODE,
					 literal ? literal : "");
	if (type == CMARK_NODE_SOFTBREAK || type == CMARK_NODE_LINEBREAK)
		return append_table_item(cell, TABLE_ITEM_BREAK, NULL);
	for (child = cmark_node_first_child(node); child;
	     child = cmark_node_next(child)) {
		rc = collect_cell_items(renderer, child, cell);
		if (rc != MD_OK)
			return rc;
	}
	if (type == CMARK_NODE_LINK) {
		rc = append_table_link_destination(cell, cmark_node_get_url(node));
		return rc == MD_OK ? set_item_links(renderer, cell, first, cmark_node_get_url(node)) : rc;
	}
	return MD_OK;
}

static void measure_table_cell(struct table_cell_text *cell)
{
	struct table_inline_item *item;
	size_t offset;
	size_t length;
	size_t i;
	unsigned int current = 0u;
	unsigned int maximum = 1u;
	unsigned int minimum = 1u;

	for (i = 0u; i < cell->items.len; i++) {
		item = md_array_get(&cell->items, i);
		if (item->kind == TABLE_ITEM_BREAK) {
			if (current > maximum)
				maximum = current;
			current = 0u;
			continue;
		}
		current += item->width;
		if (item->kind != TABLE_ITEM_TEXT) {
			if (item->width > minimum)
				minimum = item->width;
			continue;
		}
		for (offset = 0u; item->text[offset]; offset += length) {
			length = md_utf8_grapheme_len(
				item->text + offset, strlen(item->text + offset));
			if ((unsigned int)md_utf8_grapheme_width_n(
				    item->text + offset, length) > minimum) {
				minimum = (unsigned int)md_utf8_grapheme_width_n(
					item->text + offset, length);
			}
		}
	}
	if (current > maximum)
		maximum = current;
	cell->min_width = minimum;
	cell->preferred_width = maximum < minimum ? minimum : maximum;
}

static int collect_table(struct morph_md_kitty *renderer, cmark_node *node,
			 struct md_array *rows, size_t *col_count)
{
	struct table_row_text *row_text;
	struct table_cell_text *cell_text;
	cmark_node *row;
	cmark_node *cell;
	int rc;

	md_array_init(rows, sizeof(struct table_row_text));
	*col_count = 0;
	for (row = cmark_node_first_child(node); row; row = cmark_node_next(row)) {
		row_text = md_array_push(rows);
		if (!row_text)
			return MD_ERR_NOMEM;
		md_array_init(&row_text->cells, sizeof(struct table_cell_text));
		for (cell = cmark_node_first_child(row); cell; cell = cmark_node_next(cell)) {
			cell_text = md_array_push(&row_text->cells);
			if (!cell_text)
				return MD_ERR_NOMEM;
			table_cell_init(cell_text);
			rc = collect_cell_items(renderer, cell, cell_text);
			if (rc != MD_OK)
				return rc;
			measure_table_cell(cell_text);
		}
		if (row_text->cells.len > *col_count)
			*col_count = row_text->cells.len;
	}
	return MD_OK;
}

static int table_line_append_text(struct table_cell_line *line,
				  const char *text, size_t len,
				  unsigned int width, unsigned int attributes,
				  const char *link)
{
	struct table_line_piece *piece;
	int rc;

	piece = line->pieces.len ?
		md_array_get(&line->pieces, line->pieces.len - 1u) : NULL;
	if (!piece || piece->kind != TABLE_ITEM_TEXT ||
	    piece->attributes != attributes || piece->link != link) {
		piece = md_array_push(&line->pieces);
		if (!piece)
			return MD_ERR_NOMEM;
		memset(piece, 0, sizeof(*piece));
		piece->kind = TABLE_ITEM_TEXT;
		piece->attributes = attributes;
		piece->link = link;
		md_buf_init(&piece->text);
	}
	rc = md_buf_append(&piece->text, text, len);
	if (rc == MD_OK)
		line->width += width;
	return rc;
}

static int table_line_append_visual(struct table_cell_line *line,
				    struct table_inline_item *item)
{
	struct table_line_piece *piece = md_array_push(&line->pieces);

	if (!piece)
		return MD_ERR_NOMEM;
	memset(piece, 0, sizeof(*piece));
	piece->kind = item->kind;
	piece->attributes = item->attributes;
	piece->link = item->link;
	piece->item = item;
	md_buf_init(&piece->text);
	line->width += item->width;
	if (item->rows > line->height)
		line->height = item->rows;
	return MD_OK;
}

struct table_wrap_state {
	struct table_cell_text *cell;
	struct table_cell_line *line;
	struct md_buf pending_space;
	unsigned int pending_width;
	unsigned int width;
	unsigned int attributes;
	const char *link;
};

static int table_wrap_new_line(struct table_wrap_state *state)
{
	struct table_cell_line *line = md_array_push(&state->cell->lines);

	if (!line)
		return MD_ERR_NOMEM;
	memset(line, 0, sizeof(*line));
	md_array_init(&line->pieces, sizeof(struct table_line_piece));
	line->height = 1;
	state->line = line;
	state->pending_space.len = 0u;
	if (state->pending_space.data)
		state->pending_space.data[0] = '\0';
	state->pending_width = 0u;
	return MD_OK;
}

static void table_wrap_clear_pending(struct table_wrap_state *state)
{
	state->pending_space.len = 0u;
	if (state->pending_space.data)
		state->pending_space.data[0] = '\0';
	state->pending_width = 0u;
}

static int table_wrap_consume_pending(struct table_wrap_state *state)
{
	int rc = MD_OK;

	if (state->line->width > 0u && state->pending_space.len > 0u) {
		rc = table_line_append_text(
			state->line, state->pending_space.data,
			state->pending_space.len, state->pending_width,
			state->attributes, state->link);
	}
	table_wrap_clear_pending(state);
	return rc;
}

static int table_wrap_place_text(struct table_wrap_state *state,
				 const char *text, size_t len,
				 unsigned int width)
{
	int rc;

	if (state->line->width > 0u &&
	    state->line->width + state->pending_width + width > state->width) {
		rc = table_wrap_new_line(state);
		if (rc != MD_OK)
			return rc;
	}
	rc = table_wrap_consume_pending(state);
	return rc == MD_OK ?
		table_line_append_text(state->line, text, len, width,
				       state->attributes, state->link) : rc;
}

static int table_wrap_place_emergency(struct table_wrap_state *state,
				      const char *text, size_t len)
{
	size_t offset = 0u;
	size_t length;
	unsigned int width;
	int rc;

	while (offset < len) {
		length = md_utf8_grapheme_len(text + offset, len - offset);
		width = (unsigned int)md_utf8_grapheme_width_n(
			text + offset, length);
		rc = table_wrap_place_text(
			state, text + offset, length, width);
		if (rc != MD_OK)
			return rc;
		offset += length;
	}
	return MD_OK;
}

static size_t table_text_chunk_len(const char *text, size_t len)
{
	size_t current_len;
	size_t next;
	size_t next_len;

	current_len = md_utf8_grapheme_len(text, len);
	next = current_len;
	while (next < len) {
		next_len = md_utf8_grapheme_len(text + next, len - next);
		if (md_utf8_is_space_n(text + next, next_len) ||
		    md_utf8_break_allowed_between(
			    text + next - current_len, current_len,
			    text + next, next_len))
			break;
		current_len = next_len;
		next += next_len;
	}
	return next;
}

static int table_wrap_text_item(struct table_wrap_state *state,
				const struct table_inline_item *item)
{
	const char *text = item->text;
	size_t len = strlen(text);
	size_t offset = 0u;
	size_t length;
	unsigned int width;
	int rc;

	while (offset < len) {
		length = md_utf8_grapheme_len(text + offset, len - offset);
		if (md_utf8_is_space_n(text + offset, length)) {
			rc = md_buf_append(
				&state->pending_space, text + offset, length);
			if (rc != MD_OK)
				return rc;
			state->pending_width +=
				(unsigned int)md_utf8_grapheme_width_n(
					text + offset, length);
			offset += length;
			continue;
		}
		length = table_text_chunk_len(text + offset, len - offset);
		width = (unsigned int)md_utf8_display_width_n(
			text + offset, length);
		if (width > state->width)
			rc = table_wrap_place_emergency(
				state, text + offset, length);
		else
			rc = table_wrap_place_text(
				state, text + offset, length, width);
		if (rc != MD_OK)
			return rc;
		offset += length;
	}
	return MD_OK;
}

static int table_wrap_atomic_item(struct table_wrap_state *state,
				  struct table_inline_item *item)
{
	int rc;

	if (item->kind == TABLE_ITEM_IMAGE) {
		unsigned int rows = (unsigned int)item->rows;

		fit_placeholder_dimensions(&item->width, &rows, state->width);
		item->rows = (int)rows;
	}
	if (state->line->width > 0u &&
	    state->line->width + state->pending_width + item->width >
		    state->width) {
		rc = table_wrap_new_line(state);
		if (rc != MD_OK)
			return rc;
	}
	rc = table_wrap_consume_pending(state);
	if (rc != MD_OK)
		return rc;
	if (item->kind == TABLE_ITEM_MATH ||
	    item->kind == TABLE_ITEM_IMAGE)
		return table_line_append_visual(state->line, item);
	return table_line_append_visual(state->line, item);
}

static int table_cell_wrap(struct table_cell_text *cell, unsigned int width)
{
	struct table_wrap_state state;
	struct table_inline_item *item;
	struct table_cell_line *line;
	size_t i;
	int rc;

	memset(&state, 0, sizeof(state));
	state.cell = cell;
	state.width = width > 0u ? width : 1u;
	md_buf_init(&state.pending_space);
	rc = table_wrap_new_line(&state);
	for (i = 0u; rc == MD_OK && i < cell->items.len; i++) {
		item = md_array_get(&cell->items, i);
		state.attributes = item->attributes;
		state.link = item->link;
		if (item->kind == TABLE_ITEM_TEXT)
			rc = table_wrap_text_item(&state, item);
		else if (item->kind == TABLE_ITEM_BREAK)
			rc = table_wrap_new_line(&state);
		else
			rc = table_wrap_atomic_item(&state, item);
	}
	table_wrap_clear_pending(&state);
	cell->height = 0;
	for (i = 0u; i < cell->lines.len; i++) {
		line = md_array_get(&cell->lines, i);
		cell->height += line->height;
	}
	if (cell->height == 0)
		cell->height = 1;
	md_buf_cleanup(&state.pending_space);
	return rc;
}

static unsigned int table_available_content_width(
	const struct morph_md_kitty *renderer, size_t col_count)
{
	uint64_t content;
	uint64_t overhead;
	unsigned int left = renderer->options.content_padding_left_columns;
	unsigned int right = renderer->options.content_padding_right_columns;

	content = renderer->viewport_columns;
	if (content > (uint64_t)left + right)
		content -= (uint64_t)left + right;
	else
		content = 1u;
	overhead = 3u * col_count + 1u;
	return content > overhead ? (unsigned int)(content - overhead) : 0u;
}

static int resolve_table_columns(struct md_array *rows, size_t col_count,
				 unsigned int available, unsigned int *widths)
{
	struct md_table_column_constraint *columns;
	struct table_row_text *row;
	struct table_cell_text *cell;
	size_t r;
	size_t c;
	int rc;

	columns = calloc(col_count ? col_count : 1u, sizeof(*columns));
	if (!columns)
		return MD_ERR_NOMEM;
	for (c = 0u; c < col_count; c++) {
		columns[c].min_width = 1u;
		columns[c].preferred_width = 1u;
	}
	for (r = 0u; r < rows->len; r++) {
		row = md_array_get(rows, r);
		for (c = 0u; c < row->cells.len; c++) {
			cell = md_array_get(&row->cells, c);
			if (cell->min_width > columns[c].min_width)
				columns[c].min_width = cell->min_width;
			if (cell->preferred_width > columns[c].preferred_width)
				columns[c].preferred_width =
					cell->preferred_width;
		}
	}
	rc = md_table_size_columns(columns, col_count, available, widths);
	free(columns);
	return rc;
}

static int wrap_table_cells(struct md_array *rows, size_t col_count,
			    const unsigned int *widths)
{
	struct table_row_text *row;
	struct table_cell_text *cell;
	size_t r;
	size_t c;
	int rc;

	for (r = 0u; r < rows->len; r++) {
		row = md_array_get(rows, r);
		for (c = 0u; c < row->cells.len && c < col_count; c++) {
			cell = md_array_get(&row->cells, c);
			rc = table_cell_wrap(cell, widths[c]);
			if (rc != MD_OK)
				return rc;
		}
	}
	return MD_OK;
}

static int print_border(struct morph_md_kitty *renderer, const char *left,
			const char *mid, const char *right,
			const unsigned int *widths, size_t col_count)
{
	size_t c;
	unsigned int i;
	int rc;

	rc = renderer_puts(renderer, left);
	for (c = 0u; c < col_count; c++) {
		for (i = 0u; rc == MD_OK && i < widths[c] + 2u; i++)
			rc = renderer_puts(renderer, "─");
		if (rc == MD_OK)
			rc = renderer_puts(renderer,
					   c + 1u == col_count ? right : mid);
	}
	return rc == MD_OK ? renderer_putc(renderer, '\n') : rc;
}

static struct table_cell_line *table_cell_physical_line(
	struct table_cell_text *cell, int physical_row, int *line_row)
{
	struct table_cell_line *line;
	int top = 0;
	size_t i;

	if (!cell)
		return NULL;
	for (i = 0u; i < cell->lines.len; i++) {
		line = md_array_get(&cell->lines, i);
		if (physical_row >= top &&
		    physical_row < top + line->height) {
			*line_row = physical_row - top;
			return line;
		}
		top += line->height;
	}
	return NULL;
}

static int render_table_visual_row(struct morph_md_kitty *renderer,
				   struct table_inline_item *item,
				   unsigned int row)
{
	mjx_buf *buffer;
	int rc;

	if (row == 0u) {
		if (item->kind == TABLE_ITEM_MATH) {
			buffer = render_formula_buffer(
				renderer, item->text, strlen(item->text),
				item->style);
			if (!buffer)
				return MD_ERR_PARSE;
			rc = send_kitty_rgba(
				renderer, buffer, item->width,
				(unsigned int)item->rows, item->style == MJX_STYLE_INLINE,
				&item->image_id);
			mjx_buf_free(buffer);
		} else {
			rc = send_kitty_png_file(
				renderer, item->text, item->width,
				(unsigned int)item->rows, &item->image_id);
		}
		if (rc != MD_OK)
			return rc;
	}
	if (item->image_id == 0u)
		return MD_ERR_INVALID;
	return render_placeholder_row(
		renderer, item->image_id, row, item->width);
}

static int render_inline_code(struct morph_md_kitty *renderer,
			      const char *literal)
{
	int rc;
	int reset_rc;

	rc = renderer_control_puts(renderer, "\033[2m");
	if (rc == MD_OK)
		rc = renderer_puts(renderer, literal ? literal : "");
	reset_rc = renderer_control_puts(renderer, "\033[22m");
	return rc == MD_OK ? reset_rc : rc;
}

static unsigned int table_line_piece_width(
	const struct table_line_piece *piece)
{
	if (piece->kind == TABLE_ITEM_TEXT)
		return (unsigned int)md_utf8_display_width_n(
			piece->text.data, piece->text.len);
	return piece->item ? piece->item->width : 0u;
}

static int render_table_piece_padding(struct morph_md_kitty *renderer,
				      const struct table_line_piece *piece)
{
	unsigned int width = table_line_piece_width(piece);
	unsigned int column;
	int rc = MD_OK;

	for (column = 0u; rc == MD_OK && column < width; column++)
		rc = renderer_putc(renderer, ' ');
	return rc;
}

static int render_inline_attributes(struct morph_md_kitty *renderer,
				    unsigned int attributes, int enable)
{
	int rc = MD_OK;

	if (attributes & INLINE_BOLD)
		rc = renderer_control_puts(renderer, enable ? "\033[1m" : "\033[22m");

	if (rc == MD_OK && (attributes & INLINE_ITALIC))
		rc = renderer_control_puts(renderer, enable ? "\033[3m" : "\033[23m");

	if (rc == MD_OK && (attributes & INLINE_STRIKE))
		rc = renderer_control_puts(renderer, enable ? "\033[9m" : "\033[29m");

	return rc;
}

static int render_table_cell_line(struct morph_md_kitty *renderer,
				  struct table_cell_line *line,
				  unsigned int line_row)
{
	struct table_line_piece *piece;
	unsigned int content_row;
	unsigned int visual_row;
	unsigned int visual_top;
	size_t i;
	int rc = MD_OK;
	int linked;

	if (!line)
		return MD_OK;
	content_row = (unsigned int)line->height / 2u;
	for (i = 0u; rc == MD_OK && i < line->pieces.len; i++) {
		piece = md_array_get(&line->pieces, i);
		linked = piece->link && line_row == content_row;
		rc = linked ? renderer_control_printf(
			renderer, "\033]8;;%s\033\\", piece->link) : MD_OK;
		if (rc == MD_OK)
			rc = render_inline_attributes(renderer, piece->attributes, 1);
		if (rc != MD_OK)
			return rc;

		if (piece->kind == TABLE_ITEM_MATH ||
		    piece->kind == TABLE_ITEM_IMAGE) {
			visual_top = content_row - (unsigned int)piece->item->rows / 2u;
			if (line_row >= visual_top &&
			    line_row < visual_top + (unsigned int)piece->item->rows) {
				visual_row = line_row - visual_top;
				rc = render_table_visual_row(
					renderer, piece->item, visual_row);
			} else {
				rc = render_table_piece_padding(renderer, piece);
			}
		} else if (piece->kind == TABLE_ITEM_CODE &&
			   line_row == content_row) {
			rc = render_inline_code(renderer, piece->item->text);
		} else if (piece->kind == TABLE_ITEM_TEXT &&
			   line_row == content_row) {
			rc = renderer_visible_write(
				renderer, piece->text.data, piece->text.len);
		} else {
			rc = render_table_piece_padding(renderer, piece);
		}

		if (linked && renderer_control_puts(renderer, "\033]8;;\033\\") != MD_OK &&
		    rc == MD_OK)
			rc = -EIO;
		if (render_inline_attributes(renderer, piece->attributes, 0) != MD_OK &&
		    rc == MD_OK)
			rc = -EIO;
	}
	return rc;
}

struct inline_flow {
	struct morph_md_kitty *renderer;
	struct table_cell_text run;
	unsigned int indent;
	const char *prefix;
	int emitted;
	int block_spacing;
};

static int inline_flow_flush(struct inline_flow *flow)
{
	struct morph_md_kitty *renderer = flow->renderer;
	struct table_cell_line *line;
	unsigned int left = renderer->options.content_padding_left_columns;
	unsigned int start = left + flow->indent;
	unsigned int edge = content_right_edge(renderer);
	unsigned int row;
	unsigned int column;
	size_t i;
	int rc;

	if (flow->run.items.len == 0u)
		return MD_OK;

	rc = table_cell_wrap(&flow->run, edge > start ? edge - start : 1u);
	renderer->wrap_suppression++;
	for (i = 0u; rc == MD_OK && i < flow->run.lines.len; i++) {
		line = md_array_get(&flow->run.lines, i);
		for (row = 0u; rc == MD_OK && row < (unsigned int)line->height; row++) {
			if (!renderer->line_started) {
				rc = renderer_start_content_line(renderer);
				if (flow->prefix && row == (unsigned int)line->height / 2u) {
					if (rc == MD_OK)
						rc = renderer_puts(renderer, flow->prefix);
				} else {
					for (column = 0u; rc == MD_OK && column < flow->indent; column++)
						rc = renderer_putc(renderer, ' ');
				}
			}

			if (rc == MD_OK)
				rc = render_table_cell_line(renderer, line, row);

			if (rc == MD_OK)
				rc = renderer_newline(renderer);
		}

		flow->prefix = NULL;
	}

	renderer->wrap_suppression--;
	table_cell_cleanup(&flow->run);
	table_cell_init(&flow->run);
	flow->emitted = 1;
	flow->block_spacing = 0;
	return rc;
}

static int inline_flow_block(struct inline_flow *flow, cmark_node *node)
{
	struct morph_md_kitty *renderer = flow->renderer;
	const char *literal = morph_md_math_literal(node);
	int rc = inline_flow_flush(flow);

	if (rc == MD_OK && renderer->line_started)
		rc = renderer_newline(renderer);

	if (rc == MD_OK && flow->emitted && !flow->block_spacing)
		rc = renderer_newline(renderer);

	if (rc == MD_OK)
		rc = render_formula(renderer, literal ? literal : "",
				    literal ? strlen(literal) : 0u, MJX_STYLE_DISPLAY);

	if (rc == MD_OK)
		rc = renderer_puts(renderer, "\n\n");

	flow->emitted = 1;
	flow->block_spacing = 1;
	return rc;
}

static int inline_flow_collect(struct inline_flow *flow, cmark_node *node,
			       unsigned int attributes)
{
	struct morph_md_kitty *renderer = flow->renderer;
	cmark_node_type type = cmark_node_get_type(node);
	const char *kind = cmark_node_get_type_string(node);
	const char *literal = cmark_node_get_literal(node);
	struct table_inline_item *item;
	cmark_node *child;
	size_t first = flow->run.items.len;
	size_t link_first = first;
	size_t i;
	int rc = MD_OK;

	if (type == MORPH_MD_NODE_MATH_BLOCK)
		return inline_flow_block(flow, node);

	if (type == CMARK_NODE_IMAGE ||
	    (type == CMARK_NODE_LINK && !renderer->previewing &&
	     is_video_path(cmark_node_get_url(node)) && renderer->options.media)) {
		rc = inline_flow_flush(flow);
		if (rc == MD_OK)
			rc = type == CMARK_NODE_IMAGE ? render_image_node(renderer, node) :
				collect_media(renderer, "video", cmark_node_get_url(node));

		flow->emitted = 1;
		flow->block_spacing = 0;
		return rc;
	}

	if (type == MORPH_MD_NODE_MATH_INLINE && !renderer->previewing) {
		rc = append_table_math(renderer, &flow->run, node);
	} else if (type == CMARK_NODE_TEXT || type == MORPH_MD_NODE_MATH_INLINE) {
		if (type == MORPH_MD_NODE_MATH_INLINE)
			literal = morph_md_math_literal(node);

		rc = append_table_text(&flow->run, literal ? literal : "");
	} else if (type == CMARK_NODE_CODE) {
		rc = append_table_item(&flow->run, TABLE_ITEM_CODE, literal ? literal : "");
	} else if (type == CMARK_NODE_SOFTBREAK || type == CMARK_NODE_LINEBREAK) {
		if (flow->run.items.len > 0u &&
		    (!cmark_node_next(node) ||
		     cmark_node_get_type(cmark_node_next(node)) != MORPH_MD_NODE_MATH_BLOCK))
			rc = append_table_item(&flow->run, TABLE_ITEM_BREAK, NULL);
	} else {
		if (type == CMARK_NODE_STRONG)
			attributes |= INLINE_BOLD;

		if (type == CMARK_NODE_EMPH)
			attributes |= INLINE_ITALIC;

		if (kind && strcmp(kind, "strikethrough") == 0)
			attributes |= INLINE_STRIKE;

		for (child = cmark_node_first_child(node); rc == MD_OK && child;
		     child = cmark_node_next(child))
			rc = inline_flow_collect(flow, child, attributes);

		first = flow->run.items.len;
		if (rc == MD_OK && type == CMARK_NODE_LINK)
			rc = append_table_link_destination(&flow->run, cmark_node_get_url(node));
		if (rc == MD_OK && type == CMARK_NODE_LINK)
			rc = set_item_links(renderer, &flow->run, link_first, cmark_node_get_url(node));

		for (i = first; i < flow->run.items.len; i++) {
			item = md_array_get(&flow->run.items, i);
			item->attributes = attributes;
		}

		return rc;
	}

	for (i = first; i < flow->run.items.len; i++) {
		item = md_array_get(&flow->run.items, i);
		item->attributes = attributes;
	}

	return rc;
}

static int contains_math(cmark_node *node)
{
	cmark_node *child;
	cmark_node_type type = cmark_node_get_type(node);

	if (type == MORPH_MD_NODE_MATH_INLINE || type == MORPH_MD_NODE_MATH_BLOCK)
		return 1;

	for (child = cmark_node_first_child(node); child; child = cmark_node_next(child)) {
		if (contains_math(child))
			return 1;
	}

	return 0;
}

static int render_math_flow(struct morph_md_kitty *renderer, cmark_node *node)
{
	struct inline_flow flow = {0};
	unsigned int left = renderer->options.content_padding_left_columns;
	int rc;

	flow.renderer = renderer;
	flow.indent = renderer->line_started && renderer->content_column > left ?
		renderer->content_column - left : 0u;
	flow.prefix = renderer->inline_prefix;
	renderer->inline_prefix = NULL;
	if (flow.prefix)
		flow.indent = (unsigned int)md_utf8_display_width(flow.prefix);

	table_cell_init(&flow.run);
	rc = inline_flow_collect(&flow, node, 0u);
	if (rc == MD_OK)
		rc = inline_flow_flush(&flow);

	if (rc == MD_OK && !flow.block_spacing && renderer->item_depth == 0)
		rc = renderer_newline(renderer);

	table_cell_cleanup(&flow.run);
	return rc;
}

static int print_table_cell(struct morph_md_kitty *renderer,
			    struct table_cell_text *cell, unsigned int width,
			    int physical_row)
{
	int line_row = 0;
	struct table_cell_line *line = table_cell_physical_line(
		cell, physical_row, &line_row);
	unsigned int used = line ? line->width : 0u;
	unsigned int i;
	int rc;

	rc = renderer_putc(renderer, ' ');
	if (rc == MD_OK)
		rc = render_table_cell_line(
			renderer, line, (unsigned int)line_row);
	for (i = used; rc == MD_OK && i < width; i++)
		rc = renderer_putc(renderer, ' ');
	return rc == MD_OK ? renderer_putc(renderer, ' ') : rc;
}

static int print_table_row(struct morph_md_kitty *renderer,
			   struct table_row_text *row,
			   const unsigned int *widths, size_t col_count)
{
	struct table_cell_text *cell;
	size_t c;
	int row_height = 1;
	int physical;
	int rc = MD_OK;

	for (c = 0u; c < row->cells.len; c++) {
		cell = md_array_get(&row->cells, c);
		if (cell->height > row_height)
			row_height = cell->height;
	}
	for (physical = 0; rc == MD_OK && physical < row_height; physical++) {
		rc = renderer_puts(renderer, "│");
		for (c = 0u; rc == MD_OK && c < col_count; c++) {
			cell = c < row->cells.len ?
				md_array_get(&row->cells, c) : NULL;
			rc = print_table_cell(
				renderer, cell, widths[c], physical);
			if (rc == MD_OK)
				rc = renderer_puts(renderer, "│");
		}
		if (rc == MD_OK)
			rc = renderer_putc(renderer, '\n');
	}
	return rc;
}

static int render_table_rows(struct morph_md_kitty *renderer,
			     struct md_array *rows,
			     const unsigned int *widths, size_t col_count)
{
	struct table_row_text *row;
	size_t r;
	int rc;

	rc = print_border(renderer, "┌", "┬", "┐", widths, col_count);
	for (r = 0u; rc == MD_OK && r < rows->len; r++) {
		row = md_array_get(rows, r);
		rc = print_table_row(renderer, row, widths, col_count);
		if (rc == MD_OK && r == 0u)
			rc = print_border(renderer, "├", "┼", "┤",
					  widths, col_count);
	}
	if (rc == MD_OK)
		rc = print_border(renderer, "└", "┴", "┘", widths, col_count);
	return rc == MD_OK ? renderer_putc(renderer, '\n') : rc;
}

static int render_table(struct morph_md_kitty *renderer, cmark_node *node)
{
	struct md_array rows;
	size_t col_count;
	unsigned int *widths;
	unsigned int available;
	int rc;

	rc = collect_table(renderer, node, &rows, &col_count);
	if (rc != MD_OK) {
		table_rows_cleanup(&rows);
		return rc;
	}
	widths = calloc(col_count ? col_count : 1u, sizeof(*widths));
	if (!widths) {
		table_rows_cleanup(&rows);
		return MD_ERR_NOMEM;
	}
	available = table_available_content_width(renderer, col_count);
	rc = resolve_table_columns(&rows, col_count, available, widths);
	if (rc == MD_OK)
		rc = wrap_table_cells(&rows, col_count, widths);
	if (rc == MD_OK)
		rc = render_table_rows(renderer, &rows, widths, col_count);
	free(widths);
	table_rows_cleanup(&rows);
	return rc;
}

static int render_heading(struct morph_md_kitty *renderer, cmark_node *node)
{
	static const char *const styles[] = {
		"\033[1;4;38;5;81m",
		"\033[1;38;5;75m",
		"\033[1;38;5;110m",
		"\033[1;38;5;146m",
		"\033[1;38;5;180m",
		"\033[1;38;5;244m"
	};
	static const char *const prefixes[] = {
		"", "▌ ", "› ", "· ", "  ", "  "
	};
	int level;
	int rc;
	int reset_rc;

	level = cmark_node_get_heading_level(node);
	if (level < 1 || level > 6)
		level = 6;
	rc = renderer_start_content_line(renderer);
	if (rc == MD_OK)
		rc = renderer_control_puts(renderer, styles[level - 1]);
	if (rc == MD_OK)
		rc = renderer_puts(renderer, prefixes[level - 1]);
	if (rc == MD_OK)
		rc = contains_math(node) ? render_math_flow(renderer, node) :
			render_children(renderer, node);
	reset_rc = renderer_control_puts(renderer, "\033[0m");
	if (reset_rc == MD_OK && !contains_math(node))
		reset_rc = renderer_puts(renderer, "\n\n");
	return rc == MD_OK ? reset_rc : rc;
}

static int renderer_write_ansi(struct morph_md_kitty *renderer,
			       const char *text, size_t len)
{
	size_t control_end;
	size_t offset = 0u;
	size_t plain_start = 0u;
	int rc = MD_OK;

	while (offset < len) {
		if ((unsigned char)text[offset] != 0x1bu) {
			offset++;
			continue;
		}
		rc = renderer_visible_write(renderer, text + plain_start,
					    offset - plain_start);
		if (rc != MD_OK)
			return rc;
		control_end = offset + 1u;
		if (control_end < len && text[control_end] == '[') {
			control_end++;
			while (control_end < len &&
			       ((unsigned char)text[control_end] < 0x40u ||
				(unsigned char)text[control_end] > 0x7eu))
				control_end++;
			if (control_end < len)
				control_end++;
		}
		if (control_end == offset + 1u)
			control_end = control_end < len ? control_end + 1u : len;
		rc = renderer_write(renderer, text + offset, control_end - offset);
		if (rc != MD_OK)
			return rc;
		offset = control_end;
		plain_start = offset;
	}
	return renderer_visible_write(renderer, text + plain_start,
				      len - plain_start);
}

static size_t code_language_len(const char *language)
{
	size_t len = 0u;

	if (!language)
		return 0u;
	while (language[len] && language[len] != ' ' &&
	       language[len] != '\t' && language[len] != '\n')
		len++;
	return len;
}

static int highlight_code(const char *language, size_t language_len,
			  const char *code,
			  char **highlighted, size_t *highlighted_len)
{
	struct morph_md_sbuf output;

	morph_md_sbuf_init(&output, NULL, 0u);
	morph_md_highlight_code(language ? language : "", language_len,
				code, strlen(code), &output, NULL, NULL);
	if (output.len == SIZE_MAX)
		return MD_ERR_NOMEM;
	*highlighted = malloc(output.len + 1u);
	if (!*highlighted)
		return MD_ERR_NOMEM;
	*highlighted_len = output.len;
	morph_md_sbuf_init(&output, *highlighted, output.len + 1u);
	morph_md_highlight_code(language ? language : "", language_len,
				code, strlen(code), &output, NULL, NULL);
	(*highlighted)[output.len] = '\0';
	*highlighted_len = output.len;
	return MD_OK;
}

static unsigned int code_panel_width(
	const struct morph_md_kitty *renderer)
{
	unsigned int left = renderer->options.content_padding_left_columns;
	unsigned int right_edge = content_right_edge(renderer);

	return right_edge > left ? right_edge - left : 1u;
}

static int render_code_rule(struct morph_md_kitty *renderer,
			    const char *language, size_t language_len,
			    int header)
{
	const char *label = language_len > 0u ? language : "code";
	size_t label_len = language_len > 0u ? language_len : 4u;
	unsigned int label_width = (unsigned int)md_utf8_display_width_n(
		label, label_len);
	unsigned int used = header ? label_width + 4u : 1u;
	unsigned int width = code_panel_width(renderer);
	unsigned int i;
	int rc;

	rc = renderer_control_puts(renderer, "\033[2;38;5;244m");
	if (rc == MD_OK)
		rc = renderer_puts(renderer, header ? "──" : "─");
	if (header && rc == MD_OK)
		rc = renderer_control_puts(renderer, "\033[1;38;5;75m");
	if (header && rc == MD_OK)
		rc = renderer_putc(renderer, ' ');
	if (header && rc == MD_OK)
		rc = renderer_visible_write(renderer, label, label_len);
	if (header && rc == MD_OK)
		rc = renderer_putc(renderer, ' ');
	if (rc == MD_OK)
		rc = renderer_control_puts(renderer, "\033[2;38;5;244m");
	for (i = used; rc == MD_OK && i < width; i++)
		rc = renderer_puts(renderer, "─");
	if (rc == MD_OK)
		rc = renderer_control_puts(renderer, "\033[0m");
	if (rc == MD_OK)
		rc = renderer_putc(renderer, '\n');
	return rc;
}

static int render_code_line(struct morph_md_kitty *renderer,
			    const char *line, size_t len)
{
	int rc;

	rc = renderer_write_ansi(renderer, line, len);
	if (rc == MD_OK)
		rc = renderer_control_puts(renderer, "\033[0m");
	if (rc == MD_OK)
		rc = renderer_putc(renderer, '\n');
	return rc;
}

static int render_code_body(struct morph_md_kitty *renderer,
			    const char *highlighted, size_t len)
{
	size_t end;
	size_t offset = 0u;
	int rc;

	if (len == 0u)
		return render_code_line(renderer, "", 0u);
	while (offset < len) {
		end = offset;
		while (end < len && highlighted[end] != '\n')
			end++;
		rc = render_code_line(renderer, highlighted + offset,
				      end - offset);
		if (rc != MD_OK)
			return rc;
		offset = end < len ? end + 1u : end;
	}
	return MD_OK;
}

static int render_code_block(struct morph_md_kitty *renderer, cmark_node *node,
			     const char *literal)
{
	const char *language = cmark_node_get_fence_info(node);
	char *highlighted = NULL;
	size_t highlighted_len = 0u;
	size_t language_len = code_language_len(language);
	int rc;

	renderer->wrap_suppression++;
	rc = highlight_code(language, language_len, literal,
			    &highlighted, &highlighted_len);
	if (rc == MD_OK && renderer->line_started)
		rc = renderer_putc(renderer, '\n');
	if (rc == MD_OK)
		rc = render_code_rule(renderer, language, language_len, 1);
	if (rc == MD_OK)
		rc = render_code_body(renderer, highlighted, highlighted_len);
	if (rc == MD_OK)
		rc = render_code_rule(renderer, language, language_len, 0);
	free(highlighted);
	renderer->wrap_suppression--;
	return rc;
}

static int render_link_node(struct morph_md_kitty *renderer, cmark_node *node)
{
	struct md_buf target;
	const char *url = cmark_node_get_url(node);
	int rc;
	int close_rc;

	md_buf_init(&target);
	rc = terminal_link_target(renderer, &target, url ? url : "");
	if (rc == MD_OK)
		rc = renderer_link_begin(renderer, target.data);
	if (rc == MD_OK)
		rc = render_children(renderer, node);
	if (rc == MD_OK)
		rc = renderer_printf(renderer, " (%s)", url ? url : "");
	close_rc = renderer_link_end(renderer);
	md_buf_cleanup(&target);
	return rc == MD_OK ? close_rc : rc;
}

static int render_node(struct morph_md_kitty *renderer, cmark_node *node)
{
	const char *literal;
	const char *kind;
	cmark_node_type type;
	int rc;

	type = cmark_node_get_type(node);
	kind = cmark_node_get_type_string(node);
	literal = cmark_node_get_literal(node);
	if (type == MORPH_MD_NODE_MATH_INLINE ||
	    type == MORPH_MD_NODE_MATH_BLOCK) {
		literal = morph_md_math_literal(node);
		if (type == MORPH_MD_NODE_MATH_BLOCK && renderer->line_started)
			if (renderer_putc(renderer, '\n') != MD_OK)
				return -EIO;
		rc = render_formula(renderer, literal ? literal : "",
				    literal ? strlen(literal) : 0u,
				    type == MORPH_MD_NODE_MATH_BLOCK ?
				    MJX_STYLE_DISPLAY : MJX_STYLE_INLINE);
		if (rc == MD_OK && type == MORPH_MD_NODE_MATH_BLOCK)
			rc = renderer_puts(renderer, "\n\n");
		return rc;
	}
	if (type == CMARK_NODE_TEXT && literal)
		return render_text_with_math(renderer, literal);
	if (type == CMARK_NODE_STRONG) {
		rc = renderer_control_puts(renderer, "\033[1m");
		if (rc == MD_OK)
			rc = render_children(renderer, node);
		if (renderer_control_puts(renderer, "\033[0m") != MD_OK &&
		    rc == MD_OK)
			rc = -EIO;
		return rc;
	}
	if (type == CMARK_NODE_EMPH) {
		rc = renderer_control_puts(renderer, "\033[3m");
		if (rc == MD_OK)
			rc = render_children(renderer, node);
		if (renderer_control_puts(renderer, "\033[0m") != MD_OK &&
		    rc == MD_OK)
			rc = -EIO;
		return rc;
	}
	if (type == CMARK_NODE_LINK) {
		if (!renderer->previewing && is_video_path(cmark_node_get_url(node)) &&
		    renderer->options.media)
			return collect_media(renderer, "video",
					     cmark_node_get_url(node));
		return render_link_node(renderer, node);
	}
	if (type == CMARK_NODE_CODE && literal) {
		return render_inline_code(renderer, literal);
	}
	if (type == CMARK_NODE_CODE_BLOCK && literal) {
		return render_code_block(renderer, node, literal);
	}
	if (type == CMARK_NODE_SOFTBREAK || type == CMARK_NODE_LINEBREAK) {
		return renderer_putc(renderer, '\n');
	}
	if (type == CMARK_NODE_IMAGE) {
		return render_image_node(renderer, node);
	}
	if (kind && strcmp(kind, "table") == 0) {
		renderer->wrap_suppression++;
		rc = render_table(renderer, node);
		renderer->wrap_suppression--;
		return rc;
	}
	if (kind && strcmp(kind, "tasklist") == 0)
		return render_task_item(renderer, node);
	if (type == CMARK_NODE_LIST)
		return render_list(renderer, node);
	if (type == CMARK_NODE_ITEM)
		return render_item(renderer, node);
	if (type == CMARK_NODE_HEADING)
		return render_heading(renderer, node);
	if (type == CMARK_NODE_PARAGRAPH) {
		if (contains_math(node))
			return render_math_flow(renderer, node);

		rc = render_children(renderer, node);
		if (rc == MD_OK)
			rc = renderer_puts(renderer,
					   renderer->item_depth > 0 ? "\n" : "\n\n");
		return rc;
	}
	if (type == CMARK_NODE_BLOCK_QUOTE)
		return render_children(renderer, node);
	if (type == CMARK_NODE_DOCUMENT)
		return render_children(renderer, node);
	return render_children(renderer, node);
}

static size_t completed_source_len(const struct morph_md_kitty *renderer)
{
	size_t i;

	if (renderer->finalized)
		return renderer->markdown.len;
	for (i = renderer->markdown.len; i > 0u; i--)
		if (renderer->markdown.data[i - 1u] == '\n')
			return i;
	return 0u;
}

static size_t source_line_offset(const char *source, size_t len, int line)
{
	size_t offset = 0u;
	int current = 1;

	while (offset < len && current < line) {
		if (source[offset] == '\n')
			current++;
		offset++;
	}
	return offset;
}

static size_t active_table_start(const char *source, size_t len,
				 int enable_gfm)
{
	cmark_node *doc;
	cmark_node *node;
	const char *kind;
	size_t line_start;
	size_t line_end;
	size_t start = len;

	if (!enable_gfm || len == 0u ||
	    (len >= 2u && source[len - 1u] == '\n' &&
	     source[len - 2u] == '\n'))
		return len;
	doc = parse_markdown(source, len, 1, 0);
	if (!doc)
		return len;
	node = cmark_node_last_child(doc);
	kind = node ? cmark_node_get_type_string(node) : NULL;
	if (kind && strcmp(kind, "table") == 0)
		start = source_line_offset(source, len,
					   cmark_node_get_start_line(node));
	cmark_node_free(doc);
	if (start < len)
		return start;
	line_end = len;
	if (line_end > 0u && source[line_end - 1u] == '\n')
		line_end--;
	line_start = line_end;
	while (line_start > 0u && source[line_start - 1u] != '\n')
		line_start--;
	if (memchr(source + line_start, '|', line_end - line_start))
		start = line_start;
	return start;
}

static int fence_line(const char *line, size_t len,
		      char *marker, size_t *count)
{
	size_t i = 0u;

	while (i < len && i < 3u && line[i] == ' ')
		i++;
	if (i >= len || (line[i] != '`' && line[i] != '~'))
		return 0;
	*marker = line[i];
	*count = 0u;
	while (i < len && line[i] == *marker) {
		(*count)++;
		i++;
	}
	return *count >= 3u;
}

static size_t active_fence_start(const char *source, size_t len)
{
	size_t line_start = 0u;
	size_t line_end;
	size_t open_start = len;
	size_t count;
	size_t open_count = 0u;
	char marker;
	char open_marker = '\0';

	while (line_start < len) {
		line_end = line_start;
		while (line_end < len && source[line_end] != '\n')
			line_end++;
		if (fence_line(source + line_start, line_end - line_start,
			       &marker, &count)) {
			if (open_start == len) {
				open_start = line_start;
				open_marker = marker;
				open_count = count;
			} else if (marker == open_marker && count >= open_count) {
				open_start = len;
				open_marker = '\0';
				open_count = 0u;
			}
		}
		line_start = line_end < len ? line_end + 1u : len;
	}
	return open_start;
}

static size_t active_display_math_start(const char *source, size_t len)
{
	size_t i;
	size_t open = len;
	const char *close = NULL;

	for (i = 0u; i + 1u < len; i++) {
		if (source[i] == '\\' && source[i + 1u] == '[') {
			if (open == len) {
				open = i;
				close = "\\]";
			}
			i++;
			continue;
		}
		if (open != len && close && source[i] == close[0] &&
		    source[i + 1u] == close[1]) {
			open = len;
			close = NULL;
			i++;
			continue;
		}
		if (source[i] == '$' && source[i + 1u] == '$') {
			if (open == len) {
				open = i;
				close = "$$";
			} else if (close && close[0] == '$') {
				open = len;
				close = NULL;
			}
			i++;
		}
	}
	return open;
}

static size_t active_source_start(struct morph_md_kitty *renderer,
				  const char *source, size_t len)
{
	size_t start;
	size_t candidate;

	start = active_table_start(
		source, len,
		(renderer->options.features & MORPH_MD_FEATURE_GFM) != 0u);
	candidate = active_fence_start(source, len);
	if (candidate < start)
		start = candidate;
	if ((renderer->options.features & MORPH_MD_FEATURE_MATH) != 0u) {
		candidate = active_display_math_start(source, len);
		if (candidate < start)
			start = candidate;
	}
	return start;
}

static size_t completed_block_source_len(const char *source, size_t len)
{
	size_t line_start = 0u;
	size_t stable_end = 0u;
	size_t i;

	for (i = 0u; i < len; i++) {
		size_t cursor;
		int blank = 1;

		if (source[i] != '\n')
			continue;
		for (cursor = line_start; cursor < i; cursor++) {
			if (source[cursor] != ' ' && source[cursor] != '\t' &&
			    source[cursor] != '\r') {
				blank = 0;
				break;
			}
		}
		if (blank)
			stable_end = i + 1u;
		line_start = i + 1u;
	}
	return stable_end;
}

static size_t output_row_count(const struct md_buf *output)
{
	size_t rows = 0u;
	size_t i;

	for (i = 0u; i < output->len; i++)
		if (output->data[i] == '\n')
			rows++;
	if (output->len > 0u && output->data[output->len - 1u] != '\n')
		rows++;
	return rows;
}

static size_t output_row_offset(const struct md_buf *output, size_t row)
{
	size_t current = 0u;
	size_t i;

	if (row == 0u)
		return 0u;
	for (i = 0u; i < output->len; i++) {
		if (output->data[i] != '\n')
			continue;
		current++;
		if (current == row)
			return i + 1u;
	}
	return output->len;
}

static int capture_snapshot(struct morph_md_kitty *renderer,
			    const char *source, size_t len,
			    int include_bottom)
{
	cmark_node *doc;
	unsigned int i;
	int rc;

	renderer->snapshot_output.len = 0u;
	if (renderer->snapshot_output.data)
		renderer->snapshot_output.data[0] = '\0';
	clear_media(renderer);
	renderer->capturing_snapshot = 1;
	renderer->content_column = renderer->options.initial_cursor_column;
	renderer->line_started =
		renderer->options.initial_cursor_column > 0u;
	for (i = 0u; i < renderer->options.content_padding_top_rows; i++) {
		rc = renderer_newline(renderer);
		if (rc != MD_OK)
			goto out;
	}
	doc = parse_markdown(
		source, len,
		(renderer->options.features & MORPH_MD_FEATURE_GFM) != 0u,
		(renderer->options.features & MORPH_MD_FEATURE_MATH) != 0u);
	if (!doc) {
		rc = MD_ERR_PARSE;
		goto out;
	}
	rc = render_node(renderer, doc);
	cmark_node_free(doc);
	for (i = 0u;
	     rc == MD_OK && include_bottom &&
	     i < renderer->options.content_padding_bottom_rows;
	     i++)
		rc = renderer_newline(renderer);
out:
	renderer->capturing_snapshot = 0;
	return rc;
}

struct morph_md_kitty *morph_md_kitty_create(
	const struct morph_md_kitty_options *options)
{
	struct morph_md_kitty *renderer;
	mjx_opts mjx_options;

	renderer = calloc(1u, sizeof(*renderer));
	if (!renderer)
		return NULL;
	if (options)
		renderer->options = *options;
	else
		renderer->options.terminal_fd = STDOUT_FILENO;
	if (renderer->options.link_base_directory) {
		renderer->options.link_base_directory =
			strdup(renderer->options.link_base_directory);
		if (!renderer->options.link_base_directory) {
			free(renderer);
			return NULL;
		}
	}
	if (!renderer->options.write)
		renderer->options.write = stdout_write;
	if (renderer->options.font_size <= 0.0)
		renderer->options.font_size =
			terminal_cell_size(renderer).height * 0.85;
	if (renderer->options.dpi == 0)
		renderer->options.dpi = 72u;
	if (!options) {
		renderer->options.features = MORPH_MD_FEATURE_GFM;
	}

	if ((renderer->options.features & MORPH_MD_FEATURE_MATH) != 0u) {
		memset(&mjx_options, 0, sizeof(mjx_options));
		mjx_options.font_path = renderer->options.font_path;
		mjx_options.font_size = renderer->options.font_size;
		mjx_options.fg_color = renderer->options.fg_color ?
				       renderer->options.fg_color : 0xFFFFFFFFu;
		mjx_options.bg_color = renderer->options.bg_color;
		mjx_options.dpi = renderer->options.dpi;
		renderer->math = mjx_init(&mjx_options);
		if (!renderer->math) {
			free((void *)renderer->options.link_base_directory);
			free(renderer);
			return NULL;
		}
	}
	md_buf_init(&renderer->markdown);
	md_buf_init(&renderer->frame_output);
	md_buf_init(&renderer->snapshot_output);
	md_buf_init(&renderer->preview_output);
	md_array_init(&renderer->lists, sizeof(struct list_state));
	md_array_init(&renderer->media, sizeof(struct media_ref));
	md_array_init(&renderer->images, sizeof(char *));
	md_strmap_init(&renderer->image_paths);
	return renderer;
}

int morph_md_kitty_append(struct morph_md_kitty *renderer,
			  const char *bytes,
			  size_t len,
			  int is_final)
{
	if (!renderer || (!bytes && len > 0))
		return MD_ERR_INVALID;
	if (renderer->finalized)
		return MD_ERR_INVALID;
	if (md_buf_append(&renderer->markdown, bytes, len) != MD_OK)
		return MD_ERR_NOMEM;
	renderer->finalized = is_final != 0;
	return MD_OK;
}

static int write_snapshot_frame(struct morph_md_kitty *renderer,
				const char *bytes, size_t len)
{
	int frame_started;
	int end_rc;
	int rc;

	if (len == 0u)
		return MD_OK;
	rc = morph_md_kitty_begin_frame(renderer);
	frame_started = rc == MD_OK;
	if (rc == MD_OK)
		rc = renderer_write(renderer, bytes, len);
	end_rc = frame_started ? morph_md_kitty_end_frame(renderer) : rc;
	return rc == MD_OK ? end_rc : rc;
}

static int emit_snapshot_range(struct morph_md_kitty *renderer,
			       size_t start, size_t end)
{
	struct media_ref *media;
	size_t cursor = start;
	size_t i;
	int rc = MD_OK;

	for (i = 0u; rc == MD_OK && i < renderer->media.len; i++) {
		media = md_array_get(&renderer->media, i);
		if (!media || media->output_offset < start ||
		    media->output_offset + MEDIA_MARKER_SIZE > end)
			continue;
		if (media->output_offset < cursor)
			continue;
		rc = write_snapshot_frame(
			renderer, renderer->snapshot_output.data + cursor,
			media->output_offset - cursor);
		if (rc == MD_OK && renderer->options.media &&
		    media->type && media->path)
			renderer->options.media(
				media->type, media->path,
				renderer->options.media_user_data);
		cursor = media->output_offset + MEDIA_MARKER_SIZE;
	}
	if (rc == MD_OK)
		rc = write_snapshot_frame(
			renderer, renderer->snapshot_output.data + cursor,
			end - cursor);
	return rc;
}

static int replace_preview(struct morph_md_kitty *renderer,
			   const char *bytes, size_t len)
{
	int rc;

	if (!renderer->options.preview)
		return MD_OK;
	if (len == renderer->preview_output.len &&
	    (len == 0u || memcmp(bytes, renderer->preview_output.data, len) == 0))
		return MD_OK;
	rc = renderer->options.preview(bytes, len, renderer->options.user_data);
	if (rc != MD_OK)
		return rc;
	renderer->preview_output.len = 0u;
	if (renderer->preview_output.data)
		renderer->preview_output.data[0] = '\0';
	return md_buf_append(&renderer->preview_output, bytes, len);
}

static int render_stable_prefix(struct morph_md_kitty *renderer, size_t stable_len)
{
	size_t offset;
	size_t rows;
	int rc;

	if (!renderer->finalized && stable_len == renderer->stable_source_len)
		return MD_OK;
	rc = replace_preview(renderer, NULL, 0u);
	if (rc != MD_OK)
		return rc;
	/* Resize only changes the offset into a new snapshot. Already committed
	 * rows stay in scrollback; they are never repainted at the new width. */
	if (renderer->stable_source_len > 0u &&
	    renderer->stable_columns != renderer->viewport_columns) {
		rc = capture_snapshot(renderer, renderer->markdown.data,
				      renderer->stable_source_len, 0);
		if (rc != MD_OK)
			return rc;
		renderer->emitted_rows = output_row_count(&renderer->snapshot_output);
	}
	rc = capture_snapshot(renderer, renderer->markdown.data, stable_len,
			      renderer->finalized);
	if (rc != MD_OK)
		return rc;
	rows = output_row_count(&renderer->snapshot_output);
	offset = output_row_offset(&renderer->snapshot_output, renderer->emitted_rows);
	rc = emit_snapshot_range(renderer, offset, renderer->snapshot_output.len);
	if (rc == MD_OK) {
		renderer->stable_source_len = stable_len;
		renderer->emitted_rows = rows;
		renderer->stable_columns = renderer->viewport_columns;
	}
	clear_media(renderer);
	return rc;
}

static int render_mutable_preview(struct morph_md_kitty *renderer)
{
	unsigned int initial_column = renderer->options.initial_cursor_column;
	unsigned int top_rows = renderer->options.content_padding_top_rows;
	size_t start = renderer->stable_source_len;
	size_t len = renderer->markdown.len - start;
	int rc;

	if (!renderer->options.preview)
		return MD_OK;
	if (len == 0u)
		return replace_preview(renderer, NULL, 0u);
	if (renderer->preview_source_len == renderer->markdown.len &&
	    renderer->preview_columns == renderer->viewport_columns)
		return MD_OK;
	if (start > 0u) {
		renderer->options.initial_cursor_column = 0u;
		renderer->options.content_padding_top_rows = 0u;
	}
	renderer->previewing = 1;
	rc = capture_snapshot(renderer, renderer->markdown.data + start, len, 0);
	renderer->previewing = 0;
	renderer->options.initial_cursor_column = initial_column;
	renderer->options.content_padding_top_rows = top_rows;
	if (rc != MD_OK)
		return rc;
	len = renderer->snapshot_output.len;
	while (len > 0u && renderer->snapshot_output.data[len - 1u] == '\n')
		len--;
	rc = replace_preview(renderer, renderer->snapshot_output.data, len);
	if (rc == MD_OK) {
		renderer->preview_source_len = renderer->markdown.len;
		renderer->preview_columns = renderer->viewport_columns;
	}
	clear_media(renderer);
	return rc;
}

int morph_md_kitty_render(struct morph_md_kitty *renderer)
{
	size_t source_len;
	size_t stable_len;
	size_t active_start;
	int rc;

	if (!renderer)
		return MD_ERR_INVALID;
	renderer->viewport_columns = renderer->options.terminal_columns ?
		renderer->options.terminal_columns :
		terminal_column_count(renderer->options.terminal_fd);
	renderer->viewport_rows = renderer->options.terminal_rows ?
		renderer->options.terminal_rows :
		terminal_row_count(renderer->options.terminal_fd);
	source_len = completed_source_len(renderer);
	stable_len = renderer->stable_source_len;
	if (renderer->finalized)
		stable_len = source_len;
	else if (source_len != renderer->committed_source_len) {
		stable_len = completed_block_source_len(renderer->markdown.data, source_len);
		if (stable_len > renderer->stable_source_len) {
			active_start = active_source_start(renderer, renderer->markdown.data,
						   source_len);
			if (active_start < stable_len)
				stable_len = active_start;
		}
	}
	rc = render_stable_prefix(renderer, stable_len);
	if (rc != MD_OK)
		return rc;
	renderer->committed_source_len = source_len;
	return render_mutable_preview(renderer);
}

int morph_md_kitty_write_text(struct morph_md_kitty *renderer,
			      const char *bytes, size_t len)
{
	if (!renderer || (!bytes && len > 0u))
		return MD_ERR_INVALID;
	if (renderer->viewport_columns == 0u)
		renderer->viewport_columns = renderer->options.terminal_columns ?
			renderer->options.terminal_columns :
			terminal_column_count(renderer->options.terminal_fd);
	return renderer_visible_write(renderer, bytes, len);
}

int morph_md_kitty_begin_frame(struct morph_md_kitty *renderer)
{
	int rc;

	if (!renderer)
		return MD_ERR_INVALID;
	if (renderer->frame_depth > 0) {
		renderer->frame_depth++;
		return MD_OK;
	}
	renderer->frame_output.len = 0u;
	if (renderer->frame_output.data)
		renderer->frame_output.data[0] = '\0';
	renderer->frame_depth = 1;
	rc = renderer_control_puts(renderer, "\033[?2026h");
	if (rc != MD_OK)
		renderer->frame_depth = 0;
	return rc;
}

int morph_md_kitty_end_frame(struct morph_md_kitty *renderer)
{
	int rc;

	if (!renderer || renderer->frame_depth <= 0)
		return MD_ERR_INVALID;
	if (renderer->frame_depth > 1) {
		renderer->frame_depth--;
		return MD_OK;
	}
	rc = renderer_control_puts(renderer, "\033[?2026l");
	renderer->frame_depth = 0;
	if (rc == MD_OK)
		rc = renderer->options.write(renderer->frame_output.data,
					     renderer->frame_output.len,
					     renderer->options.user_data);
	renderer->frame_output.len = 0u;
	if (renderer->frame_output.data)
		renderer->frame_output.data[0] = '\0';
	if (renderer->options.write == stdout_write)
		fflush(stdout);
	return rc;
}

int morph_md_kitty_clear(struct morph_md_kitty *renderer)
{
	int rc;

	if (!renderer)
		return MD_ERR_INVALID;
	rc = renderer_control_puts(
		renderer, "\033_Ga=d,d=A,q=2\033\\\033[H\033[2J");
	if (rc == MD_OK) {
		renderer->content_column = 0u;
		renderer->line_started = 0;
		renderer->committed_source_len = 0u;
		renderer->emitted_rows = 0u;
		renderer->stable_source_len = 0u;
		renderer->preview_source_len = 0u;
		renderer->stable_columns = 0u;
		renderer->preview_columns = 0u;
		rc = replace_preview(renderer, NULL, 0u);
	}
	return rc;
}

void morph_md_kitty_destroy(struct morph_md_kitty *renderer)
{
	size_t i;
	char **image;

	if (!renderer)
		return;
	if (renderer->frame_depth > 0) {
		renderer->frame_depth = 1;
		(void)morph_md_kitty_end_frame(renderer);
	}
	md_buf_cleanup(&renderer->markdown);
	md_buf_cleanup(&renderer->frame_output);
	md_buf_cleanup(&renderer->snapshot_output);
	md_buf_cleanup(&renderer->preview_output);
	md_array_cleanup(&renderer->lists);
	clear_media(renderer);
	md_array_cleanup(&renderer->media);
	for (i = 0; i < renderer->images.len; i++) {
		image = md_array_get(&renderer->images, i);
		if (*image && renderer->options.release_image)
			renderer->options.release_image(*image,
						 renderer->options.image_user_data);
		else
			free(*image);
	}
	md_array_cleanup(&renderer->images);
	md_strmap_cleanup(&renderer->image_paths);
	mjx_free(renderer->math);
	free((void *)renderer->options.link_base_directory);
	free(renderer);
}
