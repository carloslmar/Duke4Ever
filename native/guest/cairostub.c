/*
 * The cartridge's libtheoradec was built with Theora's debug telemetry, which draws
 * with cairo. The game never enables telemetry, so these entry points only need to exist.
 */
#define STUB(name) void *name(void) { return 0; }
STUB(cairo_set_line_join) STUB(cairo_set_font_size) STUB(cairo_destroy) STUB(cairo_surface_destroy)
STUB(cairo_set_line_width) STUB(cairo_image_surface_get_data) STUB(cairo_fill) STUB(cairo_image_surface_create)
STUB(cairo_text_path) STUB(cairo_set_line_cap) STUB(cairo_rectangle) STUB(cairo_set_source_rgb)
STUB(cairo_line_to) STUB(cairo_set_source_rgba) STUB(cairo_text_extents) STUB(cairo_move_to)
STUB(cairo_show_text) STUB(cairo_stroke) STUB(cairo_image_surface_get_stride) STUB(cairo_select_font_face)
STUB(cairo_stroke_preserve) STUB(cairo_create)
