/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / MPEG-1/2 video decoder filter
 *  based on libmpeg2 (http://libmpeg2.sourceforge.net/)
 *
 */

#include <gpac/filters.h>
#include <string.h>
#include <stdio.h>

#include <mpeg2.h>

/* A whole elementary stream in one packet, from the reframer next door: it has
 * no timestamps. Any other codec id is a pid of a demultiplexer. */
#define MPEG2V_RAW_ES	GF_4CC('M', '2', 'V', ' ')

/* libmpeg2 gives frame periods in 1/27000000 s; the output keeps that unit */
#define MPEG2V_TIMESCALE	27000000

typedef struct
{
	GF_FilterPid *ipid, *opid;

	mpeg2dec_t *decoder;
	const mpeg2_info_t *info;

	Bool raw_es;
	u32 in_timescale;

	u32 width, height, chroma_width, chroma_height;
	u32 frame_period;
	u64 next_cts;
	Bool seq_ready, has_cts;
} GF_Mpeg2DecCtx;

static void mpeg2vdec_close(GF_Mpeg2DecCtx *ctx)
{
	if (ctx->decoder)
		mpeg2_close(ctx->decoder);
	ctx->decoder = NULL;
	ctx->info = NULL;
	ctx->seq_ready = GF_FALSE;
	ctx->has_cts = GF_FALSE;
	ctx->next_cts = 0;
}

static GF_Err mpeg2vdec_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	const GF_PropertyValue *prop;
	GF_Mpeg2DecCtx *ctx = (GF_Mpeg2DecCtx *)gf_filter_get_udta(filter);

	if (is_remove)
	{
		if (ctx->opid)
		{
			gf_filter_pid_remove(ctx->opid);
			ctx->opid = NULL;
		}
		mpeg2vdec_close(ctx);
		ctx->ipid = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;

	prop = gf_filter_pid_get_property(pid, GF_PROP_PID_CODECID);
	if (!prop)
		return GF_NOT_SUPPORTED;
	ctx->raw_es = (prop->value.uint == MPEG2V_RAW_ES) ? GF_TRUE : GF_FALSE;
	ctx->ipid = pid;

	prop = gf_filter_pid_get_property(pid, GF_PROP_PID_TIMESCALE);
	ctx->in_timescale = (prop && prop->value.uint) ? prop->value.uint : 1000;

	if (!ctx->opid)
	{
		ctx->opid = gf_filter_pid_new(filter);
	}

	gf_filter_pid_copy_properties(ctx->opid, ctx->ipid);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PIXFMT, &PROP_UINT(GF_PIXEL_YUV));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_TIMESCALE, &PROP_UINT(MPEG2V_TIMESCALE));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_UNFRAMED, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DECODER_CONFIG, NULL);
	/* a demultiplexer that read the sequence header gave the size: pass it on
	 * now, the graph is resolved before the first packet */
	prop = gf_filter_pid_get_property(pid, GF_PROP_PID_WIDTH);
	if (prop)
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STRIDE, &PROP_UINT(prop->value.uint));

	return GF_OK;
}

static u8 *mpeg2vdec_copy_plane(u8 *dst, const u8 *src, u32 stride, u32 width, u32 height)
{
	u32 i;
	for (i = 0; i < height; i++)
	{
		memcpy(dst, src, width);
		dst += width;
		src += stride;
	}
	return dst;
}

/* The colours of a 4:2:2 or 4:4:4 picture on half its lines and half its
 * width: 4:2:0 is what the encoders take. The two fields of an interlaced
 * picture are of different instants, and are not mixed. */
static u8 *mpeg2vdec_reduce_plane(u8 *dst, const u8 *src, const mpeg2_sequence_t *seq, u32 width, u32 height, Bool fields)
{
	u32 x, y, nx = (seq->chroma_width < seq->width) ? 1 : 2;
	for (y = 0; y < height; y++)
	{
		/* the lines 0 and 1 of the result come from 0, 2 and 1, 3 */
		u32 a = fields ? (y / 2 * 4 + (y & 1)) : 2 * y, b = a + (fields ? 2 : 1);
		const u8 *p, *q;
		if (a >= seq->chroma_height) a = seq->chroma_height - 1;
		if (b >= seq->chroma_height) b = a;
		p = src + (size_t)a * seq->chroma_width;
		q = src + (size_t)b * seq->chroma_width;
		if (nx == 1)
			for (x = 0; x < width; x++)
				dst[x] = (u8)((p[x] + q[x] + 1) >> 1);
		else
			for (x = 0; x < width; x++)
				dst[x] = (u8)((p[2 * x] + p[2 * x + 1] + q[2 * x] + q[2 * x + 1] + 2) >> 2);
		dst += width;
	}
	return dst;
}

static void mpeg2vdec_send_frame(GF_Mpeg2DecCtx *ctx)
{
	GF_FilterPacket *dst_pck;
	u8 *output;
	u32 duration;
	const mpeg2_sequence_t *seq = ctx->info->sequence;
	const mpeg2_fbuf_t *fbuf = ctx->info->display_fbuf;
	const mpeg2_picture_t *pic = ctx->info->display_picture;

	duration = ctx->frame_period ? ctx->frame_period : 450450;
	/* a film carried at 29.97 pictures per second repeats fields: the picture
	 * then lasts three of them, not two */
	if (pic && pic->nb_fields)
		duration = duration * pic->nb_fields / 2;

	if (!ctx->raw_es)
	{
		if (pic && (pic->flags & PIC_FLAG_TAGS))
		{
			u64 cts = (((u64)pic->tag) << 32) | pic->tag2;
			ctx->next_cts = gf_timestamp_rescale(cts, ctx->in_timescale, MPEG2V_TIMESCALE);
			ctx->has_cts = GF_TRUE;
		}
		/* nothing says yet when this one is shown */
		if (!ctx->has_cts)
			return;
	}

	dst_pck = gf_filter_pck_new_alloc(ctx->opid, ctx->width * ctx->height + 2 * ctx->chroma_width * ctx->chroma_height, &output);
	if (!dst_pck) return;

	/* libmpeg2's planes cover whole macroblocks, the picture may be smaller:
	 * 1080 lines are decoded as 1088 */
	output = mpeg2vdec_copy_plane(output, fbuf->buf[0], seq->width, ctx->width, ctx->height);
	if (seq->chroma_height == seq->height)
	{
		Bool fields = (pic && !(pic->flags & PIC_FLAG_PROGRESSIVE_FRAME)) ? GF_TRUE : GF_FALSE;
		output = mpeg2vdec_reduce_plane(output, fbuf->buf[1], seq, ctx->chroma_width, ctx->chroma_height, fields);
		mpeg2vdec_reduce_plane(output, fbuf->buf[2], seq, ctx->chroma_width, ctx->chroma_height, fields);
	}
	else
	{
		output = mpeg2vdec_copy_plane(output, fbuf->buf[1], seq->chroma_width, ctx->chroma_width, ctx->chroma_height);
		mpeg2vdec_copy_plane(output, fbuf->buf[2], seq->chroma_width, ctx->chroma_width, ctx->chroma_height);
	}

	gf_filter_pck_set_cts(dst_pck, ctx->next_cts);
	gf_filter_pck_set_duration(dst_pck, duration);
	gf_filter_pck_set_sap(dst_pck, GF_FILTER_SAP_1);
	gf_filter_pck_send(dst_pck);

	ctx->next_cts += duration;
}

static void mpeg2vdec_new_sequence(GF_Mpeg2DecCtx *ctx)
{
	const mpeg2_sequence_t *seq = ctx->info->sequence;

	ctx->width = seq->picture_width;
	ctx->height = seq->picture_height;
	/* always 4:2:0 at the output, see mpeg2vdec_reduce_plane */
	ctx->chroma_width = (ctx->width + 1) / 2;
	ctx->chroma_height = (ctx->height + 1) / 2;
	ctx->frame_period = seq->frame_period;

	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_WIDTH, &PROP_UINT(ctx->width));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_HEIGHT, &PROP_UINT(ctx->height));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STRIDE, &PROP_UINT(ctx->width));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PIXFMT, &PROP_UINT(GF_PIXEL_YUV));
	/* DVD and broadcast pictures rarely have square pixels */
	if (seq->pixel_width && seq->pixel_height)
	{
		u32 a = seq->pixel_width, b = seq->pixel_height;
		while (b)
		{
			u32 t = a % b;
			a = b;
			b = t;
		}
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_SAR, &PROP_FRAC_INT(seq->pixel_width / a, seq->pixel_height / a));
	}
	/* Only what the stream says. Many say nothing, HD ones included, and the
	 * matrix is then for the encoder to choose from the picture size. Same
	 * numbering as the property's, 0 being forbidden. */
	if (seq->flags & SEQ_FLAG_COLOUR_DESCRIPTION)
	{
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_PRIMARIES, &PROP_UINT(seq->colour_primaries ? seq->colour_primaries : 2));
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_TRANSFER, &PROP_UINT(seq->transfer_characteristics ? seq->transfer_characteristics : 2));
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_MX, &PROP_UINT(seq->matrix_coefficients ? seq->matrix_coefficients : 2));
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_RANGE, &PROP_BOOL(GF_FALSE));
	}
	ctx->seq_ready = GF_TRUE;
}

/* Runs libmpeg2 over whatever is currently in its buffer, emitting each picture
 * as it becomes displayable. */
static void mpeg2vdec_parse_loop(GF_Mpeg2DecCtx *ctx)
{
	mpeg2_state_t state;

	while ((state = mpeg2_parse(ctx->decoder)) != STATE_BUFFER)
	{
		switch (state)
		{
		case STATE_SEQUENCE:
		case STATE_SEQUENCE_MODIFIED:
			mpeg2vdec_new_sequence(ctx);
			break;
		case STATE_SLICE:
		case STATE_END:
		case STATE_INVALID_END:
			if (ctx->seq_ready && ctx->info->display_fbuf)
				mpeg2vdec_send_frame(ctx);
			break;
		default:
			break;
		}
	}
}

static GF_Err mpeg2vdec_process(GF_Filter *filter)
{
	GF_FilterPacket *pck;
	u8 *data;
	u32 size;
	GF_Mpeg2DecCtx *ctx = (GF_Mpeg2DecCtx *)gf_filter_get_udta(filter);

	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (gf_filter_pid_is_eos(ctx->ipid))
		{
			Bool ok = GF_TRUE;
			if (ctx->decoder)
			{
				/* A picture only becomes displayable once libmpeg2 has seen what
				 * follows it, so at the end of the data the last pictures are still
				 * held back. Most encoders close the stream with a sequence end code
				 * and libmpeg2 flushes on that; ffmpeg's MPEG-2 output does not, and
				 * the tail of the sequence would simply be missing. Feeding one here
				 * costs nothing on a stream that already had it - the decoder just
				 * sees a second end. */
				static u8 seq_end_code[4] = {0x00, 0x00, 0x01, 0xB7};
				mpeg2_buffer(ctx->decoder, seq_end_code, seq_end_code + 4);
				mpeg2vdec_parse_loop(ctx);
				ok = ctx->seq_ready;
				mpeg2vdec_close(ctx);
			}
			gf_filter_pid_set_eos(ctx->opid);
			return ok ? GF_EOS : GF_NON_COMPLIANT_BITSTREAM;
		}
		return GF_OK;
	}

	data = (u8 *)gf_filter_pck_get_data(pck, &size);
	if (!data || !size)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OK;
	}

	if (!ctx->decoder)
	{
		ctx->decoder = mpeg2_init();
		if (!ctx->decoder)
		{
			gf_filter_pid_drop_packet(ctx->ipid);
			return GF_OUT_OF_MEM;
		}
		ctx->info = mpeg2_info(ctx->decoder);
	}

	/* Nothing can be decoded before the first sequence header. Skip to it rather
	 * than let libmpeg2 do it, so that the first picture gets its own time and
	 * not that of a picture it dropped. */
	if (!ctx->raw_es && !ctx->seq_ready)
	{
		u32 pos;
		for (pos = 0; pos + 4 <= size; pos++)
		{
			if (!data[pos] && !data[pos + 1] && (data[pos + 2] == 1) && (data[pos + 3] == 0xB3))
				break;
		}
		if (pos + 4 > size)
		{
			gf_filter_pid_drop_packet(ctx->ipid);
			return GF_OK;
		}
		data += pos;
		size -= pos;
	}

	if (!ctx->raw_es)
	{
		/* the time belongs to the first picture that starts in this packet;
		 * libmpeg2 carries it through the reordering */
		u64 cts = gf_filter_pck_get_cts(pck);
		/* set by the program stream demultiplexer on the pictures the stream
		 * does not time: they follow the last timed one, in display order */
		const GF_PropertyValue *p = gf_filter_pck_get_property_str(pck, "guessed_pts");
		if ((cts != GF_FILTER_NO_TS) && (!p || !p->value.boolean))
			mpeg2_tag_picture(ctx->decoder, (u32)(cts >> 32), (u32)cts);
	}

	/* libmpeg2 copies what it has not finished with: nothing points into the
	 * packet once the loop returns */
	mpeg2_buffer(ctx->decoder, data, data + size);
	mpeg2vdec_parse_loop(ctx);
	gf_filter_pid_drop_packet(ctx->ipid);
	return GF_OK;
}

static void mpeg2vdec_finalize(GF_Filter *filter)
{
	mpeg2vdec_close((GF_Mpeg2DecCtx *)gf_filter_get_udta(filter));
}

static const GF_FilterCapability Mpeg2DecCaps[] =
	{
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, MPEG2V_RAW_ES),
		/* From a demultiplexer. libmpeg2 finds the pictures by itself, so packets
		 * need not hold whole pictures: a PES packet is fine as it is. */
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_MPEG1),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_MPEG2_SIMPLE),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_MPEG2_MAIN),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_MPEG2_SNR),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_MPEG2_SPATIAL),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_MPEG2_HIGH),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_MPEG2_422),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
};

GF_FilterRegister Mpeg2DecoderRegister = {
	.name = "mpeg2vdec",
	GF_FS_SET_DESCRIPTION("MPEG-1/2 video decoder")
		GF_FS_SET_HELP("This filter decodes MPEG-1/2 video, from a raw elementary stream or a demultiplexer, using libmpeg2.")
			.private_size = sizeof(GF_Mpeg2DecCtx),
	SETCAPS(Mpeg2DecCaps),
	.configure_pid = mpeg2vdec_configure_pid,
	.process = mpeg2vdec_process,
	.finalize = mpeg2vdec_finalize,
};

const GF_FilterRegister * EMSCRIPTEN_KEEPALIVE mpeg2vdec_register(GF_FilterSession *session)
{
	return &Mpeg2DecoderRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_mpeg2vdec(void) {
    gf_filter_auto_register("mpeg2vdec", mpeg2vdec_register);
}
