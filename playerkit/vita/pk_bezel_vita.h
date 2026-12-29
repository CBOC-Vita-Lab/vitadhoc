/*
 * The players' bezel (pk_bezel.h) with vita2d: the texture, its see-through window, loading off the draw thread
 * and the menu's small preview. Include stb_image.h first. One per player, all calls from the drawing thread and
 * outside a scene except draw() and preview().
 *
 * Copyright CBOC-Vita. MIT licence (see playerkit/LICENSE).
 */
#ifndef PK_BEZEL_VITA_H
#define PK_BEZEL_VITA_H

#include <string>
#include <vita2d.h>
#include "pk_bezel.h"

namespace pk {

struct BezelArea { float x, y, w, h; };

class VitaBezel {
public:
	/* The bezel of (game, console tag) under root. wait: until it is read (at a game's start). log: one line about it. */
	void load(const std::string &root, const std::string &game, const std::string &tag, bool wait, void (*log)(const char *fmt, ...))
	{
		char path[PKB_PATH], name[PKB_NAME];
		fit_ = pkb_fit(root.c_str()) != 0;
		pkb_resolve(root.c_str(), game.c_str(), tag.c_str(), path, sizeof path, name, sizeof name);
		want_ = path;
		log_ = log;
		poll(wait);
	}
	/* once a frame: takes a finished load, starts the next when the wish has changed. Returns true when the screen changes. */
	bool poll(bool wait = false)
	{
		bool changed = false;
		for (;;) {
			if (pkb_poll(&job_, wait ? 1 : 0)) {
				if (want_ != job_.path) { pkb_free(&job_.img); continue; }
				drop();
				if (job_.rc == PKB_OK) upload();
				else if (log_) log_("overlay refused %s (%d, %dx%d)\n", job_.path, job_.rc, job_.img.src_w, job_.img.src_h);
				shown_ = job_.path;
				pkb_free(&job_.img);
				changed = true;
			}
			if (want_.empty()) { if (tex_) { drop(); changed = true; } shown_.clear(); return changed; }
			if (job_.busy || want_ == shown_) return changed;
			pkb_start(&job_, want_.c_str());
			if (!wait) return changed;
		}
	}
	bool active() const { return tex_ != 0; }
	/* where the picture goes: the window when there is one and fit is on, else the screen */
	BezelArea area() const
	{
		BezelArea a = { 0, 0, (float) PKB_W, (float) PKB_H };
		if (fit_ && tex_ && ww_ > 0) { a.x = (float) wx_; a.y = (float) wy_; a.w = (float) ww_; a.h = (float) wh_; }
		return a;
	}
	void draw() const { if (tex_) vita2d_draw_texture(tex_, 0, 0); }
	/* a small screen at x, y: where a 4:3 picture would go and the bezel over it */
	void preview(float x, float y, float w) const
	{
		const float k = w / PKB_W, h = PKB_H * k;
		const BezelArea a = area();
		const float ph = a.h, pw = a.h * 4.0f / 3.0f < a.w ? a.h * 4.0f / 3.0f : a.w;
		vita2d_draw_rectangle(x - 2, y - 2, w + 4, h + 4, 0xFFFFFFFFu);
		vita2d_draw_rectangle(x, y, w, h, 0xFF000000u);
		vita2d_draw_rectangle(x + (a.x + (a.w - pw) * 0.5f) * k, y + a.y * k, pw * k, ph * k, 0xFF805838u);
		if (tex_) vita2d_draw_texture_scale(tex_, x, y, k, k);
	}
private:
	void drop()
	{
		if (tex_) { vita2d_wait_rendering_done(); vita2d_free_texture(tex_); }
		tex_ = 0;
		wx_ = wy_ = ww_ = wh_ = 0;
	}
	void upload()
	{
		tex_ = vita2d_create_empty_texture_format(PKB_W, PKB_H, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
		if (!tex_) return;
		uint8_t *dst = (uint8_t *) vita2d_texture_get_datap(tex_);
		const unsigned stride = vita2d_texture_get_stride(tex_);
		for (int y = 0; y < PKB_H; y++) memcpy(dst + (size_t) y * stride, job_.img.px + (size_t) y * PKB_W * 4, (size_t) PKB_W * 4);
		vita2d_texture_set_filters(tex_, SCE_GXM_TEXTURE_FILTER_POINT, SCE_GXM_TEXTURE_FILTER_POINT);
		wx_ = job_.img.wx; wy_ = job_.img.wy; ww_ = job_.img.ww; wh_ = job_.img.wh;
		if (log_) log_("overlay %s %dx%d window %d,%d %dx%d\n", job_.path, job_.img.src_w, job_.img.src_h, wx_, wy_, ww_, wh_);
	}
	vita2d_texture *tex_ = 0;
	int wx_ = 0, wy_ = 0, ww_ = 0, wh_ = 0;
	bool fit_ = true;
	std::string want_, shown_;
	pkb_job job_ = pkb_job();
	void (*log_)(const char *, ...) = 0;
};

}  // namespace pk

#endif
