/* Lone-field handling for capture_v4l (header only, so a test program can use it too).
 *
 * Some capture drivers return a frame holding only one field when the other field is
 * missing (gvusb2, hvr955q: v4l2_buffer.field = V4L2_FIELD_TOP or V4L2_FIELD_BOTTOM in an
 * interlaced format). A lone field is half a frame period. Written as a frame of its own it
 * makes the video run ahead of the clock.
 *
 * On an unstable source the card can misread the field parity: the driver then sees two
 * fields of the same parity in a row and returns both as lone fields, 1/60 s apart. The
 * Pairer holds a lone field back; if the very next buffer is also a lone field the two are
 * woven into one frame in arrival order, whatever parity the card reported (the earlier one
 * becomes the temporally first field of the format). A held field that finds no partner is
 * filled in (the missing rows interpolated from the field that arrived) and returned before
 * the next frame. Nothing is dropped here; capture_v4l decides about dropping.
 *
 * Every uncompressed format handled (YUYV, UYVY, RGB24, GREY) is packed 8-bit, so a byte of a
 * row lines up with the same component in the rows above and below. */
#ifndef LONE_FIELDS_H
#define LONE_FIELDS_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <vector>
#include <utility>

namespace lonefield {

static inline void avg_row(unsigned char *d,const unsigned char *a,const unsigned char *b,unsigned int n) {
	for (unsigned int i=0;i < n;i++) d[i] = (unsigned char)(((unsigned int)a[i] + (unsigned int)b[i] + 1u) >> 1u);
}

/* Fill the missing field of a lone-field frame from the field that arrived.
 * have_top: the top field arrived (else the bottom).
 * woven: rows alternate top/bottom; otherwise one field fills the upper half and the other
 * the lower half (seq_top_first: the top field is the upper half, V4L2_FIELD_SEQ_TB). */
static inline void fill_lone_field(unsigned char *buf,unsigned int stride,unsigned int height,bool have_top,bool woven,bool seq_top_first) {
	if (height < 2) return;
	if (woven) {
		/* missing rows: odd if the top field arrived, even if the bottom one did */
		for (unsigned int y=have_top?1:0;y < height;y += 2) {
			unsigned char *d = buf + ((size_t)y * stride);
			if (y == 0)
				memcpy(d,d + stride,stride);
			else if (y + 1 >= height)
				memcpy(d,d - stride,stride);
			else
				avg_row(d,d - stride,d + stride,stride);
		}
	}
	else {
		/* one field after the other, fh rows each. Bottom line i sits between top
		 * lines i and i+1, top line i between bottom lines i-1 and i. */
		const unsigned int fh = height / 2;
		unsigned char *first = buf,*second = buf + ((size_t)fh * stride);
		unsigned char *top = seq_top_first ? first : second,*bot = seq_top_first ? second : first;
		if (fh == 0) return;
		for (unsigned int i=0;i < fh;i++) {
			if (have_top) {
				unsigned char *d = bot + ((size_t)i * stride);
				const unsigned char *a = top + ((size_t)i * stride);
				if (i + 1 < fh) avg_row(d,a,a + stride,stride);
				else memcpy(d,a,stride);
			}
			else {
				unsigned char *d = top + ((size_t)i * stride);
				const unsigned char *a = bot + ((size_t)i * stride);
				if (i > 0) avg_row(d,a - stride,a,stride);
				else memcpy(d,a,stride);
			}
		}
	}
}

/* copy the rows of one field from src (where it sits as the top or bottom field) to dst
 * (as the top or bottom field), same layout as fill_lone_field */
static inline void copy_field_rows(unsigned char *dst,const unsigned char *src,unsigned int stride,unsigned int height,bool src_top,bool dst_top,bool woven,bool seq_top_first) {
	if (woven) {
		for (unsigned int ys=src_top?0:1,yd=dst_top?0:1;ys < height && yd < height;ys += 2,yd += 2)
			memcpy(dst + ((size_t)yd * stride),src + ((size_t)ys * stride),stride);
	}
	else {
		const unsigned int fh = height / 2;
		const size_t so = (src_top == seq_top_first) ? 0 : (size_t)fh * stride;
		const size_t dof = (dst_top == seq_top_first) ? 0 : (size_t)fh * stride;
		memcpy(dst + dof,src + so,(size_t)fh * stride);
	}
}

struct Layout {
	unsigned int	stride = 0;
	unsigned int	height = 0;
	bool		woven = true;		/* rows alternate top/bottom (else SEQ_TB / SEQ_BT halves) */
	bool		seq_top_first = true;	/* sequential layout: the top field is the upper half */
	bool		first_top = true;	/* the format's temporally first field is the top field */
};

enum Kind {
	FRAME = 0,		/* a complete frame from the driver, unchanged */
	PAIRED_OPPOSITE,	/* two lone fields reported with opposite parity, woven */
	PAIRED_SAME,		/* two lone fields reported with the same parity, woven */
	FILLED			/* a lone field without a partner, missing field interpolated */
};

static inline const char *kind_name(Kind k) {
	switch (k) {
		case FRAME:		return "frame";
		case PAIRED_OPPOSITE:	return "paired (opposite parity)";
		case PAIRED_SAME:	return "paired (same parity)";
		case FILLED:		return "filled in";
	}
	return "?";
}

struct Out {
	unsigned char	*p = NULL;	/* frame data: the driver buffer or one of the Pairer's buffers */
	double		t = 0;		/* capture time of the (first) field */
	Kind		kind = FRAME;
	uint32_t	seq = 0;	/* driver sequence number of the (first) buffer */
	uint32_t	seq2 = 0;	/* PAIRED_*: the second buffer */
	bool		top = false;	/* FILLED: the field that arrived was the top field */
};

class Pairer {
public:
	bool		pairing = true;		/* off: every lone field is filled in at once */

	unsigned long	lone = 0;		/* lone fields seen */
	unsigned long	paired_opposite = 0;
	unsigned long	paired_same = 0;
	unsigned long	filled = 0;

	void reset_counters() { lone = paired_opposite = paired_same = filled = 0; }
	void forget() { held_ = false; }	/* stream stopped or format changed */
	bool held() const { return held_; }

	/* Feed one driver buffer. lone: the buffer holds one field (top: which one).
	 * buf may be modified (a lone field is filled in in place when pairing is off).
	 * Returns the number of frames to put out now (0, 1 or 2) in out[], in order.
	 * The pointers stay valid until the next call. */
	int feed(unsigned char *buf,bool lone_field,bool top,uint32_t seq,double t,const Layout &L,Out out[2]) {
		const size_t fsize = (size_t)L.stride * (size_t)L.height;
		int n = 0;

		if (held_ && hold_.size() != fsize) held_ = false;	/* format changed */

		if (!lone_field) {
			if (held_) emit_held_filled(L,out,n);
			out[n].p = buf; out[n].t = t; out[n].kind = FRAME; out[n].seq = seq; out[n].seq2 = seq; out[n].top = false; n++;
			return n;
		}

		lone++;

		if (!pairing) {
			if (held_) emit_held_filled(L,out,n);
			fill_lone_field(buf,L.stride,L.height,top,L.woven,L.seq_top_first);
			filled++;
			out[n].p = buf; out[n].t = t; out[n].kind = FILLED; out[n].seq = seq; out[n].seq2 = seq; out[n].top = top; n++;
			return n;
		}

		if (held_ && seq == held_seq_ + 1u) {
			/* two lone fields in a row: one complete frame, nothing to fill. The earlier
			 * field takes the format's first field, whatever parity the card reported. */
			pair_.resize(fsize);
			copy_field_rows(pair_.data(),hold_.data(),L.stride,L.height,held_top_,L.first_top,L.woven,L.seq_top_first);
			copy_field_rows(pair_.data(),buf,L.stride,L.height,top,!L.first_top,L.woven,L.seq_top_first);
			const bool same = (held_top_ == top);
			if (same) paired_same++;
			else paired_opposite++;
			held_ = false;
			out[n].p = pair_.data(); out[n].t = held_t_; out[n].kind = same ? PAIRED_SAME : PAIRED_OPPOSITE;
			out[n].seq = held_seq_; out[n].seq2 = seq; out[n].top = held_top_; n++;
			return n;
		}

		if (held_) {
			/* the held field found no partner: it goes out before this one is held */
			emit_held_filled(L,out,n);
			std::swap(hold_,out_hold_);	/* out[] points into out_hold_ now */
			out[n-1].p = out_hold_.data();
		}
		hold_.assign(buf,buf + fsize);
		held_ = true;
		held_top_ = top;
		held_seq_ = seq;
		held_t_ = t;
		return n;
	}

private:
	void emit_held_filled(const Layout &L,Out out[2],int &n) {
		fill_lone_field(hold_.data(),L.stride,L.height,held_top_,L.woven,L.seq_top_first);
		filled++;
		held_ = false;
		out[n].p = hold_.data(); out[n].t = held_t_; out[n].kind = FILLED; out[n].seq = held_seq_; out[n].seq2 = held_seq_; out[n].top = held_top_; n++;
	}

	std::vector<unsigned char>	hold_;		/* the held lone field's frame */
	std::vector<unsigned char>	out_hold_;	/* a held field being put out while the next is held */
	std::vector<unsigned char>	pair_;		/* frame woven from two lone fields */
	bool				held_ = false;
	bool				held_top_ = false;
	uint32_t			held_seq_ = 0;
	double				held_t_ = 0;
};

} /* namespace lonefield */

#endif /* LONE_FIELDS_H */
