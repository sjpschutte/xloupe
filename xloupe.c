// SPDX-License-Identifier: GPL-2.0-only
// (C) SJP Schutte 2025-2026
// Build: gcc -O2 -o xloupe xloupe.c -lxcb -lxcb-image

#include <xcb/xcb.h>
#include <xcb/xcb_image.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>

static int x_usleep(unsigned int usec)
{
        struct timespec req, rem;

        req.tv_sec  = usec / 1000000u;
        req.tv_nsec = (usec % 1000000u) * 1000u;

        while (nanosleep(&req, &rem) == -1) {
                if (errno != EINTR)
                        return -1;
                req = rem;  // continue sleeping remaining time
        }
        return 0;
}


typedef struct {
	int mag;            // integer magnification
	int lens;           // lens window size (square px)
	int offx, offy;     // desired offset of lens window from cursor
	int fps;            // 0 = event-driven; >0 = poll when grab fails
	int border_px;      // thickness of source outline (0 disables)
	uint32_t border_rgb;// 0xRRGGBB (TrueColor)
	int avoid;          // auto-increase offset to avoid self-sampling
} cfg_t;

typedef struct {
	xcb_connection_t *c;
	xcb_screen_t *scr;
	xcb_window_t root;

	xcb_window_t win;       // loupe window
	xcb_gcontext_t gc;

	// Four thin windows for the source border (override-redirect)
	xcb_window_t bw_top, bw_bot, bw_left, bw_right;

	int src_w, src_h;       // size of sampled patch (lens/mag)
	int last_wx, last_wy;   // loupe window pos cache
	int have_borders;
	xcb_image_t *last_out;

	cfg_t C;
} state_t;

static void usage(const char *argv0){
	fprintf(stderr,
	  "Usage: %s [-m mag] [-s lens_px] [-ox px] [-oy px] [-f fps]\n"
	  "          [--border px] [--bcolor 0xRRGGBB] [--no-avoid]\n"
	  "  -m         magnification (default 2)\n"
	  "  -s         lens size in pixels (default 240)\n"
	  "  -ox,-oy    lens offset from cursor (default 16,16; neg allowed)\n"
	  "  -f         FPS when not pointer-grabbed (default 0)\n"
	  "  --border   source outline thickness (default 2, 0=off)\n"
	  "  --bcolor   outline color (default 0x00FF00)\n"
	  "  --no-avoid disable auto offset increase to avoid self-sampling\n", argv0);
}

static inline uint32_t clampu32(uint32_t v, uint32_t lo, uint32_t hi)
{
	if(v < lo) return lo;
	if(v > hi) return hi;
	return v;
}

static inline int sgn(int v){ return (v < 0) ? -1 : +1; }

static void create_simple_win(state_t *S, xcb_window_t *out, uint32_t bg_pixel,
							  int w, int h)
{
	*out = xcb_generate_id(S->c);
	uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
	uint32_t vals[3] = { bg_pixel, 1, 0 };
	xcb_create_window(S->c,
		S->scr->root_depth, *out, S->root,
		0, 0, (uint16_t)w, (uint16_t)h, 0,
		XCB_WINDOW_CLASS_INPUT_OUTPUT, S->scr->root_visual,
		mask, vals);
	xcb_map_window(S->c, *out);
}

static void ensure_borders(state_t *S){
	if(S->have_borders || S->C.border_px <= 0) return;
	create_simple_win(S, &S->bw_top,   S->C.border_rgb, 1, 1);
	create_simple_win(S, &S->bw_bot,   S->C.border_rgb, 1, 1);
	create_simple_win(S, &S->bw_left,  S->C.border_rgb, 1, 1);
	create_simple_win(S, &S->bw_right, S->C.border_rgb, 1, 1);
	S->have_borders = 1;
}

static void move_border(state_t *S, xcb_window_t w, int x, int y, int width, int height){
	uint32_t g[4] = {
		(uint32_t)x, (uint32_t)y,
		(uint32_t)width, (uint32_t)height
	};
	xcb_configure_window(S->c, w,
		XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
		XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, g);
}

static void position_borders(state_t *S, int sx, int sy){
	if(!S->have_borders) return;
	int t = S->C.border_px;
	int sw = S->src_w;
	int sh = S->src_h;

	// Place borders just OUTSIDE the sampled area so they never get captured.
	// Clamp to screen to avoid huge negatives; slight truncation at edges is fine.
	int wmax = (int)S->scr->width_in_pixels;
	int hmax = (int)S->scr->height_in_pixels;

	int tx = sx;           int ty = sy - t;       int tw = sw; int th = t;
	int bx = sx;           int by = sy + sh;      int bw = sw; int bh = t;
	int lx = sx - t;       int ly = sy;           int lw = t;  int lh = sh;
	int rx = sx + sw;      int ry = sy;           int rw = t;  int rh = sh;

	// clamp sizes/positions into screen bounds (X allows negatives, but clamp anyway)
	if(tx < 0){ tw += tx; tx = 0; } if(ty < 0){ th += ty; ty = 0; }
	if(bx < 0){ bw += bx; bx = 0; } if(by < 0){ bh += by; by = 0; }
	if(lx < 0){ lw += lx; lx = 0; } if(ly < 0){ lh += ly; ly = 0; }
	if(rx < 0){ rw += rx; rx = 0; } if(ry < 0){ rh += ry; ry = 0; }

	if(tx + tw > wmax) tw = wmax - tx;
	if(bx + bw > wmax) bw = wmax - bx;
	if(lx + lw > wmax) lw = wmax - lx;
	if(rx + rw > wmax) rw = wmax - rx;

	if(ty + th > hmax) th = hmax - ty;
	if(by + bh > hmax) bh = hmax - by;
	if(ly + lh > hmax) lh = hmax - ly;
	if(ry + rh > hmax) rh = hmax - ry;

	if(tw > 0 && th > 0) move_border(S, S->bw_top,   tx, ty-2, tw, th);
	if(bw > 0 && bh > 0) move_border(S, S->bw_bot,   bx, by+2, bw, bh);
	if(lw > 0 && lh > 0) move_border(S, S->bw_left,  lx-2, ly, lw, lh);
	if(rw > 0 && rh > 0) move_border(S, S->bw_right, rx+2, ry, rw, rh);
}

static void adjust_offset_avoid(state_t *S, int *dx, int *dy)
{
	if(!S->C.avoid) return;
	int m = (S->C.mag > 0) ? S->C.mag : 1;
	int min_clear = S->C.lens + (S->C.lens / (2*m)) + 8;
	if(*dx == 0) *dx = +min_clear;
	if(*dy == 0) *dy = +min_clear;
	if(abs(*dx) < min_clear) *dx = sgn(*dx) * min_clear;
	if(abs(*dy) < min_clear) *dy = sgn(*dy) * min_clear;
}

static inline unsigned midpoint(int lo,int hi)
{
	return (lo + ((hi - lo) >> 1));
}

static void redraw(state_t *S, int cx, int cy)
{
	const cfg_t *C = &S->C;

	int dx = C->offx, dy = C->offy;
	//adjust_offset_avoid(S, &dx, &dy);

	int midx = midpoint(0,S->scr->width_in_pixels);
	int midy = midpoint(0,S->scr->height_in_pixels);
	dx = (cx < midx) ? S->src_w >> 1 : -C->lens - (S->src_w >> 1);
	dy = (cy < midy) ? S->src_h >> 1 : -C->lens - (S->src_h >> 1);

	// Place loupe window, clamped to screen
	int wx = cx + dx;
	int wy = cy + dy;
	wx = (int)clampu32(wx, 0, (uint32_t)(S->scr->width_in_pixels  - C->lens));
	wy = (int)clampu32(wy, 0, (uint32_t)(S->scr->height_in_pixels - C->lens));
	if(wx != S->last_wx || wy != S->last_wy){
		uint32_t posv[2] = { (uint32_t)wx, (uint32_t)wy };
		xcb_configure_window(S->c, S->win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, posv);
		S->last_wx = wx; S->last_wy = wy;
	}

	// Source rectangle centered at pointer, clamped to screen
	int sx = cx - S->src_w/2;
	int sy = cy - S->src_h/2;
	if(sx < 0) sx = 0;
	if(sy < 0) sy = 0;
	if(sx + S->src_w > (int)S->scr->width_in_pixels)  sx = S->scr->width_in_pixels  - S->src_w;
	if(sy + S->src_h > (int)S->scr->height_in_pixels) sy = S->scr->height_in_pixels - S->src_h;

	// Grab pixels, scale, blit
	xcb_image_t *in = xcb_image_get(S->c, S->root, sx, sy, S->src_w, S->src_h,
									~0u, XCB_IMAGE_FORMAT_Z_PIXMAP);

	if(!in) return;

	// Position border windows just outside the sampled rect
	if(S->C.border_px > 0){
		ensure_borders(S);
		position_borders(S, sx, sy);
	}

	xcb_image_t *out = xcb_image_create_native(S->c, C->lens, C->lens,
		XCB_IMAGE_FORMAT_Z_PIXMAP, S->scr->root_depth, NULL, 0, NULL);
	if(!out){ xcb_image_destroy(in); return; }

	size_t out_bytes = (size_t)out->stride * out->height;
	out->data = (uint8_t*)malloc(out_bytes);
	if(!out->data){ xcb_image_destroy(out); xcb_image_destroy(in); return; }

	// Nearest-neighbour scale
	for(int y=0; y<C->lens; y++){
		int syy = y / C->mag; if(syy >= in->height) syy = in->height - 1;
		for(int x=0; x<C->lens; x++){
			int sxx = x / C->mag; if(sxx >= in->width) sxx = in->width - 1;
			uint32_t px = xcb_image_get_pixel(in, sxx, syy);
			xcb_image_put_pixel(out, x, y, px);
		}
	}

	xcb_image_put(S->c, S->win, S->gc, out, 0, 0, 0);

	if(S->last_out){
		free(S->last_out->data);
		xcb_image_destroy(S->last_out);
	}
	S->last_out = out;
	xcb_image_destroy(in);

	xcb_flush(S->c);
}

int main(int argc, char **argv)
{
	cfg_t C = { .mag=2, .lens=240, .offx=60, .offy=60, .fps=1,
				.border_px=1, .border_rgb=0x00FF00u, .avoid=0 };
	for(int i=1;i<argc;i++){
		if(!strcmp(argv[i], "-m") && i+1<argc) C.mag = atoi(argv[++i]);
		else if(!strcmp(argv[i], "-s") && i+1<argc) C.lens = atoi(argv[++i]);
		else if(!strcmp(argv[i], "-ox") && i+1<argc) C.offx = atoi(argv[++i]);
		else if(!strcmp(argv[i], "-oy") && i+1<argc) C.offy = atoi(argv[++i]);
		else if(!strcmp(argv[i], "-f")  && i+1<argc) C.fps  = atoi(argv[++i]);
		else if(!strcmp(argv[i], "--border") && i+1<argc) C.border_px = atoi(argv[++i]);
		else if(!strcmp(argv[i], "--bcolor") && i+1<argc) C.border_rgb = (uint32_t)strtoul(argv[++i], NULL, 0);
		else if(!strcmp(argv[i], "--no-avoid")) C.avoid = 0;
		else { usage(argv[0]); return 1; }
	}
	if(C.mag < 1) C.mag = 1;
	if(C.lens < C.mag*8) C.lens = C.mag*8;

	state_t S = {0};
	S.C = C;
	S.src_w = C.lens / C.mag;
	S.src_h = C.lens / C.mag;
	S.last_wx = S.last_wy = -99999;

	int screen_n = 0;
	S.c = xcb_connect(NULL, &screen_n);
	if(xcb_connection_has_error(S.c)){ fprintf(stderr,"xcb_connect failed\n"); return 1; }

	const xcb_setup_t *setup = xcb_get_setup(S.c);
	xcb_screen_iterator_t it = xcb_setup_roots_iterator(setup);
	for(int s=0; s<screen_n; s++) xcb_screen_next(&it);
	S.scr  = it.data;
	S.root = S.scr->root;

	// Loupe window (override-redirect so WM ignores it)
	S.win = xcb_generate_id(S.c);
	uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_BORDER_PIXEL;
	uint32_t vals[4] = { S.scr->black_pixel, 1, XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_KEY_PRESS, 0xAAAAAAu };
	xcb_create_window(S.c,
		S.scr->root_depth, S.win, S.root,
		0,0, C.lens, C.lens, 1,
		XCB_WINDOW_CLASS_INPUT_OUTPUT, S.scr->root_visual,
		mask, vals);

	S.gc = xcb_generate_id(S.c);
	xcb_create_gc(S.c, S.gc, S.win, 0, NULL);
	xcb_map_window(S.c, S.win);
	xcb_flush(S.c);

	// Try to grab pointer so we get Motion + ButtonRelease
	uint8_t grabbed = 0;
	{
		xcb_grab_pointer_cookie_t ck = xcb_grab_pointer(S.c, 0, S.root,
			XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION,
			XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
			XCB_NONE, XCB_NONE, XCB_CURRENT_TIME);
		xcb_grab_pointer_reply_t *rep = xcb_grab_pointer_reply(S.c, ck, NULL);
		if(rep && rep->status == XCB_GRAB_STATUS_SUCCESS) grabbed = 1;
		free(rep);
	}

	// Initial paint at current pointer
	{
		xcb_query_pointer_cookie_t q = xcb_query_pointer(S.c, S.root);
		xcb_query_pointer_reply_t *r = xcb_query_pointer_reply(S.c, q, NULL);
		if(r){ redraw(&S, r->root_x, r->root_y); free(r); }
	}

	int running = 1;
	while(running){
		xcb_generic_event_t *ev = xcb_poll_for_event(S.c);
		if(ev){
			uint8_t type = ev->response_type & ~0x80;
			switch(type){
				case XCB_EXPOSE: {
					xcb_query_pointer_cookie_t q = xcb_query_pointer(S.c, S.root);
					xcb_query_pointer_reply_t *r = xcb_query_pointer_reply(S.c, q, NULL);
					if(r){ redraw(&S, r->root_x, r->root_y); free(r); }
				} break;
				case XCB_MOTION_NOTIFY: {
					xcb_motion_notify_event_t *e = (xcb_motion_notify_event_t*)ev;
					redraw(&S, e->root_x, e->root_y);
				} break;
				case XCB_BUTTON_RELEASE:
				case XCB_KEY_PRESS:
					running = 0; break;
				default: break;
			}
			free(ev);
		} else {
			if(!grabbed){
				// Fallback polling if another client has a grab
				xcb_query_pointer_cookie_t q = xcb_query_pointer(S.c, S.root);
				xcb_query_pointer_reply_t *r = xcb_query_pointer_reply(S.c, q, NULL);
				if(r){ redraw(&S, r->root_x, r->root_y); free(r); }
				if(C.fps > 0) x_usleep(1000000 / C.fps);
				else x_usleep(10000);
			} else {
				// If grabbed, block until next event
				ev = xcb_wait_for_event(S.c);
				if(!ev) break;
				uint8_t type = ev->response_type & ~0x80;
				if(type == XCB_MOTION_NOTIFY){
					xcb_motion_notify_event_t *e = (xcb_motion_notify_event_t*)ev;
					redraw(&S, e->root_x, e->root_y);
				} else if(type == XCB_BUTTON_RELEASE || type == XCB_KEY_PRESS){
					running = 0;
				} else if(type == XCB_EXPOSE){
					xcb_query_pointer_cookie_t q = xcb_query_pointer(S.c, S.root);
					xcb_query_pointer_reply_t *r = xcb_query_pointer_reply(S.c, q, NULL);
					if(r){ redraw(&S, r->root_x, r->root_y); free(r); }
				}
				free(ev);
			}
		}
	}

	if(S.last_out){
		free(S.last_out->data);
		xcb_image_destroy(S.last_out);
	}

	// Tear down borders (if any)
	if(S.have_borders){
		xcb_unmap_window(S.c, S.bw_top);   xcb_destroy_window(S.c, S.bw_top);
		xcb_unmap_window(S.c, S.bw_bot);   xcb_destroy_window(S.c, S.bw_bot);
		xcb_unmap_window(S.c, S.bw_left);  xcb_destroy_window(S.c, S.bw_left);
		xcb_unmap_window(S.c, S.bw_right); xcb_destroy_window(S.c, S.bw_right);
	}

	xcb_ungrab_pointer(S.c, XCB_CURRENT_TIME);
	xcb_free_gc(S.c, S.gc);
	xcb_unmap_window(S.c, S.win);
	xcb_destroy_window(S.c, S.win);
	xcb_flush(S.c);
	xcb_disconnect(S.c);
	return 0;
}

