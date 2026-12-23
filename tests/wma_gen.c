// SPDX-License-Identifier: GPL-3.0-or-later
/* Writes a silent WMA v2 file with 12 frames of 2048 samples in every packet (bit reservoir), as
 * Microsoft's encoder does. A decoder returns up to 24576 samples per packet. */
#include <libavformat/avformat.h>
#include <string.h>

int main(int argc, char **argv)
{
    enum { ALIGN = 5945, PACKETS = 40, FRAMES = 12 };
    AVFormatContext *f = NULL;
    if (argc != 2 || avformat_alloc_output_context2(&f, NULL, "asf", argv[1]) < 0) return 1;
    AVStream *s = avformat_new_stream(f, NULL);
    AVCodecParameters *p = s->codecpar;
    p->codec_type = AVMEDIA_TYPE_AUDIO;
    p->codec_id = AV_CODEC_ID_WMAV2;
    p->codec_tag = 0x161;
    p->sample_rate = 44100;
    av_channel_layout_default(&p->ch_layout, 2);
    p->block_align = ALIGN;
    p->bit_rate = (int64_t)ALIGN * 8 * 44100 / (FRAMES * 2048);
    p->bits_per_coded_sample = 16;
    p->extradata = av_mallocz(10 + AV_INPUT_BUFFER_PADDING_SIZE);
    p->extradata_size = 10;
    p->extradata[4] = 2;                         /* use_bit_reservoir */
    s->time_base = (AVRational){ 1, 44100 };
    if (avio_open(&f->pb, argv[1], AVIO_FLAG_WRITE) < 0 || avformat_write_header(f, NULL) < 0) return 1;
    for (int i = 0; i < PACKETS; i++) {
        AVPacket *k = av_packet_alloc();
        if (av_new_packet(k, ALIGN)) return 1;
        memset(k->data, 0, ALIGN);
        k->data[0] = (uint8_t)((i & 15) << 4 | FRAMES);
        k->pts = k->dts = av_rescale_q((int64_t)i * FRAMES * 2048, (AVRational){ 1, 44100 }, s->time_base);
        k->duration = av_rescale_q(FRAMES * 2048, (AVRational){ 1, 44100 }, s->time_base);
        k->flags = AV_PKT_FLAG_KEY;
        if (av_interleaved_write_frame(f, k) < 0) return 1;
        av_packet_free(&k);
    }
    av_write_trailer(f);
    avio_closep(&f->pb);
    avformat_free_context(f);
    return 0;
}
