#include "download_av.h"

#ifdef ENABLE_FFMPEG

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>

#define AV_IO_BUFFER_SIZE 32768

typedef struct {
  AVCodecContext *dec;
  AVCodecContext *enc;
  SwrContext *swr;
  AVAudioFifo *fifo;
  AVStream *out_stream;
  AVFrame *enc_frame;
  AVRational in_time_base;
  int64_t next_pts;
  int started;
  int frame_size;
  int channels;
} audio_state_t;

static void log_av_error(const char *what, int err) {
  char buf[256];
  av_strerror(err, buf, sizeof(buf));
  fprintf(stderr, "%s: %s\n", what, buf);
}

static int avio_write_cb(void *opaque, const uint8_t *buf, int buf_size) {
  size_t total = 0;
  size_t want = (size_t)buf_size;

  (void)opaque;
  while (total < want) {
    ssize_t n = write(STDOUT_FILENO, buf + total, want - total);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return AVERROR(errno);
    }
    if (n == 0)
      return AVERROR(EIO);
    total += (size_t)n;
  }
  return buf_size;
}

static int drain_encoder(audio_state_t *a, AVFormatContext *out) {
  AVPacket *pkt = av_packet_alloc();
  int ret;

  if (!pkt)
    return -1;
  for (;;) {
    ret = avcodec_receive_packet(a->enc, pkt);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
      break;
    if (ret < 0) {
      log_av_error("Audio encode", ret);
      av_packet_free(&pkt);
      return -1;
    }
    pkt->stream_index = a->out_stream->index;
    av_packet_rescale_ts(pkt, a->enc->time_base, a->out_stream->time_base);
    ret = av_interleaved_write_frame(out, pkt);
    av_packet_unref(pkt);
    if (ret < 0) {
      log_av_error("Audio write", ret);
      av_packet_free(&pkt);
      return -1;
    }
  }
  av_packet_free(&pkt);
  return 0;
}

static int encode_fifo_frame(audio_state_t *a, AVFormatContext *out) {
  int n;
  int ret;

  ret = av_frame_make_writable(a->enc_frame);
  if (ret < 0) {
    log_av_error("Audio frame", ret);
    return -1;
  }
  n = av_audio_fifo_read(a->fifo, (void **)a->enc_frame->data, a->frame_size);
  if (n != a->frame_size)
    return -1;
  a->enc_frame->nb_samples = a->frame_size;
  a->enc_frame->pts = a->next_pts;
  a->next_pts += a->frame_size;
  ret = avcodec_send_frame(a->enc, a->enc_frame);
  if (ret < 0) {
    log_av_error("Audio send", ret);
    return -1;
  }
  return drain_encoder(a, out);
}

static int handle_decoded_frame(audio_state_t *a, AVFormatContext *out, AVFrame *frame) {
  AVFrame *conv;
  int out_count;
  int got;
  int ret;

  if (!a->swr) {
    ret = swr_alloc_set_opts2(&a->swr, &a->enc->ch_layout, a->enc->sample_fmt, a->enc->sample_rate, &frame->ch_layout,
                              (enum AVSampleFormat)frame->format, frame->sample_rate, 0, NULL);
    if (ret < 0 || !a->swr) {
      log_av_error("Resampler alloc", ret);
      return -1;
    }
    ret = swr_init(a->swr);
    if (ret < 0) {
      log_av_error("Resampler init", ret);
      return -1;
    }
  }

  if (!a->started) {
    int64_t pts = frame->pts;
    if (pts == AV_NOPTS_VALUE)
      pts = 0;
    a->next_pts = av_rescale_q(pts, a->in_time_base, a->enc->time_base);
    a->started = 1;
  }

  out_count = swr_get_out_samples(a->swr, frame->nb_samples);
  if (out_count < 0) {
    log_av_error("Resampler", out_count);
    return -1;
  }
  conv = av_frame_alloc();
  if (!conv)
    return -1;
  conv->format = a->enc->sample_fmt;
  conv->sample_rate = a->enc->sample_rate;
  if (av_channel_layout_copy(&conv->ch_layout, &a->enc->ch_layout) < 0) {
    av_frame_free(&conv);
    return -1;
  }
  conv->nb_samples = out_count;
  ret = av_frame_get_buffer(conv, 0);
  if (ret < 0) {
    log_av_error("Frame buffer", ret);
    av_frame_free(&conv);
    return -1;
  }

  {
    const uint8_t *in_data[AV_NUM_DATA_POINTERS];
    int planes = frame->ch_layout.nb_channels > 1 ? frame->ch_layout.nb_channels : 1;
    for (int i = 0; i < AV_NUM_DATA_POINTERS; i++)
      in_data[i] = frame->data[i];
    if (planes > AV_NUM_DATA_POINTERS)
      planes = AV_NUM_DATA_POINTERS;
    got = swr_convert(a->swr, conv->data, out_count, in_data, frame->nb_samples);
  }
  if (got < 0) {
    log_av_error("Resample", got);
    av_frame_free(&conv);
    return -1;
  }
  if (got > 0 && av_audio_fifo_write(a->fifo, (void **)conv->data, got) != got) {
    av_frame_free(&conv);
    return -1;
  }
  av_frame_free(&conv);

  while (av_audio_fifo_size(a->fifo) >= a->frame_size) {
    if (encode_fifo_frame(a, out) != 0)
      return -1;
  }
  return 0;
}

static int flush_decoder(audio_state_t *a, AVFormatContext *out) {
  AVFrame *frame = av_frame_alloc();
  int ret;

  if (!frame)
    return -1;
  for (;;) {
    ret = avcodec_receive_frame(a->dec, frame);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
      break;
    if (ret < 0) {
      log_av_error("Audio decode", ret);
      av_frame_free(&frame);
      return -1;
    }
    ret = handle_decoded_frame(a, out, frame);
    av_frame_unref(frame);
    if (ret != 0) {
      av_frame_free(&frame);
      return -1;
    }
  }
  av_frame_free(&frame);
  return 0;
}

static int flush_audio(audio_state_t *a, AVFormatContext *out) {
  AVFrame *conv;
  int ret = 0;

  if (a->swr) {
    for (;;) {
      int out_count = swr_get_out_samples(a->swr, 0);
      int got;
      if (out_count <= 0)
        break;
      conv = av_frame_alloc();
      if (!conv)
        return -1;
      conv->format = a->enc->sample_fmt;
      conv->sample_rate = a->enc->sample_rate;
      if (av_channel_layout_copy(&conv->ch_layout, &a->enc->ch_layout) < 0) {
        av_frame_free(&conv);
        return -1;
      }
      conv->nb_samples = out_count;
      if (av_frame_get_buffer(conv, 0) < 0) {
        av_frame_free(&conv);
        return -1;
      }
      got = swr_convert(a->swr, conv->data, out_count, NULL, 0);
      if (got < 0) {
        log_av_error("Resample flush", got);
        av_frame_free(&conv);
        return -1;
      }
      if (got == 0) {
        av_frame_free(&conv);
        break;
      }
      if (av_audio_fifo_write(a->fifo, (void **)conv->data, got) != got) {
        av_frame_free(&conv);
        return -1;
      }
      av_frame_free(&conv);
    }
  }

  while (av_audio_fifo_size(a->fifo) >= a->frame_size) {
    if (encode_fifo_frame(a, out) != 0)
      return -1;
  }

  {
    int remaining = av_audio_fifo_size(a->fifo);
    if (remaining > 0) {
      int n;
      if (av_frame_make_writable(a->enc_frame) < 0)
        return -1;
      n = av_audio_fifo_read(a->fifo, (void **)a->enc_frame->data, remaining);
      if (n != remaining)
        return -1;
      av_samples_set_silence(a->enc_frame->data, n, a->frame_size - n, a->channels, a->enc->sample_fmt);
      a->enc_frame->nb_samples = a->frame_size;
      a->enc_frame->pts = a->next_pts;
      a->next_pts += a->frame_size;
      ret = avcodec_send_frame(a->enc, a->enc_frame);
      if (ret < 0) {
        log_av_error("Audio send", ret);
        return -1;
      }
      if (drain_encoder(a, out) != 0)
        return -1;
    }
  }

  ret = avcodec_send_frame(a->enc, NULL);
  if (ret < 0 && ret != AVERROR_EOF) {
    log_av_error("Audio flush", ret);
    return -1;
  }
  return drain_encoder(a, out);
}

int download_av_run(const char *input_url, int local_input, long duration_seconds) {
  AVFormatContext *in = NULL;
  AVFormatContext *out = NULL;
  AVIOContext *avio = NULL;
  AVDictionary *in_opts = NULL;
  AVDictionary *mux_opts = NULL;
  AVPacket *pkt = NULL;
  AVFrame *dec_frame = NULL;
  AVCodecContext *dec = NULL;
  AVCodecContext *enc = NULL;
  audio_state_t audio;
  int v_in = -1;
  int a_in = -1;
  AVStream *v_out = NULL;
  int ret = 0;
  int read_error = 0;
  double start_time = 0.0;
  int have_start_time = 0;

  memset(&audio, 0, sizeof(audio));
  av_log_set_level(AV_LOG_ERROR);

  in = avformat_alloc_context();
  if (!in)
    return -1;
  in->flags |= AVFMT_FLAG_GENPTS;
  if (local_input)
    av_dict_set(&in_opts, "headers", "X-R2H-Download: 1\r\n", 0);
  ret = avformat_open_input(&in, input_url, NULL, &in_opts);
  av_dict_free(&in_opts);
  if (ret < 0) {
    log_av_error("Open input", ret);
    goto end;
  }
  ret = avformat_find_stream_info(in, NULL);
  if (ret < 0) {
    log_av_error("Probe input", ret);
    goto end;
  }

  for (unsigned i = 0; i < in->nb_streams; i++) {
    enum AVMediaType type = in->streams[i]->codecpar->codec_type;
    if (v_in < 0 && type == AVMEDIA_TYPE_VIDEO)
      v_in = (int)i;
    if (a_in < 0 && type == AVMEDIA_TYPE_AUDIO)
      a_in = (int)i;
  }
  if (v_in < 0 && a_in < 0) {
    fprintf(stderr, "No audio or video stream in source\n");
    goto end;
  }

  ret = avformat_alloc_output_context2(&out, NULL, "mp4", NULL);
  if (ret < 0 || !out) {
    log_av_error("Output format", ret);
    goto end;
  }
  {
    uint8_t *iobuf = av_malloc(AV_IO_BUFFER_SIZE);
    if (!iobuf)
      goto end;
    avio = avio_alloc_context(iobuf, AV_IO_BUFFER_SIZE, 1, NULL, NULL, avio_write_cb, NULL);
    if (!avio) {
      av_free(iobuf);
      goto end;
    }
    out->pb = avio;
    out->flags |= AVFMT_FLAG_CUSTOM_IO;
  }

  if (v_in >= 0) {
    AVStream *ist = in->streams[v_in];
    v_out = avformat_new_stream(out, NULL);
    if (!v_out)
      goto end;
    if (avcodec_parameters_copy(v_out->codecpar, ist->codecpar) < 0)
      goto end;
    v_out->codecpar->codec_tag = 0;
    v_out->time_base = ist->time_base;
    v_out->avg_frame_rate = ist->avg_frame_rate;
    v_out->r_frame_rate = ist->r_frame_rate;
  }

  if (a_in >= 0) {
    AVStream *ist = in->streams[a_in];
    const AVCodec *dec_codec = avcodec_find_decoder(ist->codecpar->codec_id);
    const AVCodec *enc_codec = avcodec_find_encoder(AV_CODEC_ID_AAC);

    if (!dec_codec || !enc_codec) {
      fprintf(stderr, "Audio codec unavailable\n");
      goto end;
    }
    dec = avcodec_alloc_context3(dec_codec);
    if (!dec)
      goto end;
    if (avcodec_parameters_to_context(dec, ist->codecpar) < 0)
      goto end;
    if (avcodec_open2(dec, dec_codec, NULL) < 0)
      goto end;
    audio.in_time_base = ist->time_base;

    enc = avcodec_alloc_context3(enc_codec);
    if (!enc)
      goto end;
    enc->sample_rate = dec->sample_rate;
    if (av_channel_layout_copy(&enc->ch_layout, &dec->ch_layout) < 0)
      goto end;
    if (enc->ch_layout.nb_channels == 0)
      av_channel_layout_default(&enc->ch_layout, 2);
    enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
    enc->bit_rate = 128000;
    enc->time_base = (AVRational){1, enc->sample_rate};
    enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(enc, enc_codec, NULL) < 0)
      goto end;

    audio.dec = dec;
    audio.enc = enc;
    audio.out_stream = avformat_new_stream(out, NULL);
    if (!audio.out_stream)
      goto end;
    if (avcodec_parameters_from_context(audio.out_stream->codecpar, enc) < 0)
      goto end;
    audio.out_stream->time_base = enc->time_base;
    audio.out_stream->codecpar->codec_tag = 0;
    audio.frame_size = enc->frame_size > 0 ? enc->frame_size : 1024;
    audio.channels = enc->ch_layout.nb_channels;
    audio.fifo = av_audio_fifo_alloc(enc->sample_fmt, audio.channels, audio.frame_size);
    if (!audio.fifo)
      goto end;
    audio.enc_frame = av_frame_alloc();
    if (!audio.enc_frame)
      goto end;
    audio.enc_frame->format = enc->sample_fmt;
    audio.enc_frame->sample_rate = enc->sample_rate;
    if (av_channel_layout_copy(&audio.enc_frame->ch_layout, &enc->ch_layout) < 0)
      goto end;
    audio.enc_frame->nb_samples = audio.frame_size;
    if (av_frame_get_buffer(audio.enc_frame, 0) < 0)
      goto end;
  }

  av_dict_set(&mux_opts, "movflags", "frag_keyframe+empty_moov+default_base_moof", 0);
  ret = avformat_write_header(out, &mux_opts);
  av_dict_free(&mux_opts);
  if (ret < 0) {
    log_av_error("Write header", ret);
    goto end;
  }

  pkt = av_packet_alloc();
  dec_frame = av_frame_alloc();
  if (!pkt || !dec_frame)
    goto end;

  for (;;) {
    ret = av_read_frame(in, pkt);
    if (ret < 0) {
      if (ret != AVERROR_EOF) {
        log_av_error("Read input", ret);
        read_error = 1;
      }
      break;
    }
    if (duration_seconds > 0 && (pkt->stream_index == v_in || pkt->stream_index == a_in)) {
      int64_t ts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
      if (ts != AV_NOPTS_VALUE) {
        double t = (double)ts * av_q2d(in->streams[pkt->stream_index]->time_base);
        if (!have_start_time) {
          start_time = t;
          have_start_time = 1;
        } else if (t > start_time + (double)duration_seconds + 0.05) {
          av_packet_unref(pkt);
          break;
        }
      }
    }
    if (pkt->stream_index == v_in && v_out) {
      AVStream *ist = in->streams[v_in];
      av_packet_rescale_ts(pkt, ist->time_base, v_out->time_base);
      pkt->stream_index = v_out->index;
      ret = av_interleaved_write_frame(out, pkt);
      av_packet_unref(pkt);
      if (ret < 0) {
        log_av_error("Video write", ret);
        goto end;
      }
    } else if (pkt->stream_index == a_in && dec) {
      ret = avcodec_send_packet(dec, pkt);
      av_packet_unref(pkt);
      if (ret < 0 && ret != AVERROR(EAGAIN)) {
        log_av_error("Audio decode", ret);
        goto end;
      }
      for (;;) {
        ret = avcodec_receive_frame(dec, dec_frame);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
          break;
        if (ret < 0) {
          log_av_error("Audio decode", ret);
          goto end;
        }
        ret = handle_decoded_frame(&audio, out, dec_frame);
        av_frame_unref(dec_frame);
        if (ret != 0)
          goto end;
      }
    } else {
      av_packet_unref(pkt);
    }
  }

  if (dec) {
    ret = avcodec_send_packet(dec, NULL);
    if (ret < 0 && ret != AVERROR_EOF) {
      log_av_error("Audio flush", ret);
      goto end;
    }
    if (flush_decoder(&audio, out) != 0)
      goto end;
    if (flush_audio(&audio, out) != 0)
      goto end;
  }

  ret = av_write_trailer(out);
  if (ret < 0) {
    log_av_error("Write trailer", ret);
    goto end;
  }
  avio_flush(out->pb);
  if (read_error) {
    ret = AVERROR(EIO);
    goto end;
  }
  ret = 0;

end:
  if (dec_frame)
    av_frame_free(&dec_frame);
  if (pkt)
    av_packet_free(&pkt);
  if (audio.enc_frame)
    av_frame_free(&audio.enc_frame);
  if (audio.fifo)
    av_audio_fifo_free(audio.fifo);
  if (audio.swr)
    swr_free(&audio.swr);
  if (enc)
    avcodec_free_context(&enc);
  if (dec)
    avcodec_free_context(&dec);
  if (out) {
    if (out->pb) {
      av_freep(&out->pb->buffer);
      avio_context_free(&out->pb);
      out->pb = NULL;
    }
    avformat_free_context(out);
  }
  if (in)
    avformat_close_input(&in);
  return ret;
}

#else

int download_av_run(const char *input_url, int local_input, long duration_seconds) {
  (void)input_url;
  (void)local_input;
  (void)duration_seconds;
  return -1;
}

#endif
