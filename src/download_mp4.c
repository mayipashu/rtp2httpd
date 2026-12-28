#include "download_mp4.h"
#include <stdlib.h>
#include <string.h>

#define FOURCC(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

#define MP4_MAX_TRACKS 8
#define MP4_MAX_PENDING_RANGES 64
#define MP4_MAX_FTYP_SIZE (64 * 1024)
#define MP4_MAX_MOOV_SIZE (4 * 1024 * 1024)
#define MP4_MAX_MOOF_SIZE (16 * 1024 * 1024)

enum { MP4_STATE_HEADER = 0, MP4_STATE_SMALL_BOX, MP4_STATE_MDAT, MP4_STATE_SKIP };

typedef struct {
  uint8_t *data;
  size_t len;
  size_t cap;
} mp4_buf_t;

typedef struct {
  uint64_t offset; /* input offset while parsing, output offset after mdat */
  uint32_t size;
  uint32_t duration;
  int32_t cto;
  uint32_t flags;
} mp4_sample_t;

typedef struct {
  uint32_t track_id;
  uint32_t timescale;
  uint32_t handler;
  size_t tkhd_off, tkhd_size;
  size_t mdhd_off, mdhd_size;
  size_t hdlr_off, hdlr_size;
  size_t media_off, media_size;
  size_t dinf_off, dinf_size;
  size_t stsd_off, stsd_size;
  mp4_sample_t *samples;
  size_t sample_count;
  size_t sample_cap;
  uint64_t duration_sum;
} mp4_track_t;

typedef struct {
  int track;
  size_t start;
  size_t count;
} mp4_pending_t;

struct download_mp4 {
  download_mp4_write_fn write;
  void *write_ctx;
  long duration_seconds;

  int state;
  int failed;
  int finished;
  uint64_t input_pos;
  uint64_t output_pos;
  uint64_t box_start;
  uint64_t box_size;
  uint32_t box_type;
  size_t box_header_size;
  uint64_t payload_remaining;

  uint8_t hdr[16];
  size_t hdr_fill;

  mp4_buf_t box_buf;
  uint64_t small_remaining;

  uint8_t *moov;
  size_t moov_len;
  int have_moov;
  uint32_t movie_timescale;
  size_t mvhd_off, mvhd_size;
  mp4_track_t tracks[MP4_MAX_TRACKS];
  int track_count;

  mp4_pending_t pending[MP4_MAX_PENDING_RANGES];
  int pending_count;
};

static uint32_t mp4_r32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t mp4_r64(const uint8_t *p) {
  return ((uint64_t)mp4_r32(p) << 32) | (uint64_t)mp4_r32(p + 4);
}

static void mp4_w32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static void mp4_w64(uint8_t *p, uint64_t v) {
  mp4_w32(p, (uint32_t)(v >> 32));
  mp4_w32(p + 4, (uint32_t)v);
}

static int mp4_buf_reserve(mp4_buf_t *b, size_t extra) {
  size_t need;
  size_t cap;
  uint8_t *p;

  if (extra > SIZE_MAX - b->len)
    return -1;
  need = b->len + extra;
  if (need <= b->cap)
    return 0;

  cap = b->cap ? b->cap : 256;
  while (cap < need) {
    if (cap > SIZE_MAX / 2)
      return -1;
    cap *= 2;
  }
  p = realloc(b->data, cap);
  if (!p)
    return -1;
  b->data = p;
  b->cap = cap;
  return 0;
}

static int mp4_buf_append(mp4_buf_t *b, const void *data, size_t len) {
  if (len == 0)
    return 0;
  if (mp4_buf_reserve(b, len) != 0)
    return -1;
  memcpy(b->data + b->len, data, len);
  b->len += len;
  return 0;
}

static int mp4_buf_append_u32(mp4_buf_t *b, uint32_t v) {
  uint8_t tmp[4];
  mp4_w32(tmp, v);
  return mp4_buf_append(b, tmp, sizeof(tmp));
}

static void mp4_buf_free(mp4_buf_t *b) {
  free(b->data);
  b->data = NULL;
  b->len = b->cap = 0;
}

static int mp4_append_box(mp4_buf_t *out, uint32_t type, const uint8_t *payload, size_t len) {
  uint8_t header[8];

  if (len > 0xffffffffu - 8)
    return -1;
  mp4_w32(header, (uint32_t)(len + 8));
  mp4_w32(header + 4, type);
  if (mp4_buf_append(out, header, sizeof(header)) != 0)
    return -1;
  return mp4_buf_append(out, payload, len);
}

static size_t mp4_box_header_size(const uint8_t *p) {
  return mp4_r32(p) == 1 ? 16 : 8;
}

/* Return 1 when a box was read, 0 at the end, -1 on a malformed box. */
static int mp4_next_box(const uint8_t *buf, size_t len, size_t *pos, size_t *box_off, size_t *box_size,
                        uint32_t *type) {
  size_t p = *pos;
  uint64_t size;
  uint32_t t;
  size_t header = 8;

  if (p + 8 > len)
    return 0;
  size = mp4_r32(buf + p);
  t = mp4_r32(buf + p + 4);
  if (size == 1) {
    if (p + 16 > len)
      return -1;
    size = mp4_r64(buf + p + 8);
    header = 16;
  } else if (size == 0) {
    size = len - p;
  }
  if (size < header || size > len - p)
    return -1;
  *box_off = p;
  *box_size = (size_t)size;
  *type = t;
  *pos = p + (size_t)size;
  return 1;
}

static int mp4_find_child(const uint8_t *buf, size_t box_off, size_t box_size, uint32_t wanted, size_t *child_off,
                          size_t *child_size) {
  size_t pos = box_off + mp4_box_header_size(buf + box_off);
  size_t end = box_off + box_size;
  while (pos < end) {
    size_t off, size;
    uint32_t type;
    int r = mp4_next_box(buf, end, &pos, &off, &size, &type);
    if (r <= 0)
      return -1;
    if (type == wanted) {
      *child_off = off;
      *child_size = size;
      return 0;
    }
  }
  return -1;
}

static uint32_t mp4_mvhd_timescale(const uint8_t *box) {
  return box[8] == 1 ? mp4_r32(box + 28) : mp4_r32(box + 20);
}

static uint32_t mp4_mdhd_timescale(const uint8_t *box) {
  return box[8] == 1 ? mp4_r32(box + 28) : mp4_r32(box + 20);
}

static int mp4_parse_init(download_mp4_t *m) {
  size_t pos, off, size;
  uint32_t type;
  int r;

  if (m->moov_len < 8)
    return -1;
  if (mp4_r32(m->moov + 4) != FOURCC('m', 'o', 'o', 'v'))
    return -1;

  pos = mp4_box_header_size(m->moov);
  m->track_count = 0;
  while (pos < m->moov_len) {
    r = mp4_next_box(m->moov, m->moov_len, &pos, &off, &size, &type);
    if (r <= 0)
      return -1;
    if (type == FOURCC('m', 'v', 'h', 'd')) {
      if (size < 28)
        return -1;
      m->mvhd_off = off;
      m->mvhd_size = size;
      m->movie_timescale = mp4_mvhd_timescale(m->moov + off);
    } else if (type == FOURCC('t', 'r', 'a', 'k')) {
      mp4_track_t *tr;
      size_t tkhd_off, tkhd_size, mdia_off, mdia_size;
      size_t mdhd_off, mdhd_size, hdlr_off, hdlr_size;
      size_t minf_off, minf_size, media_off, media_size;
      size_t dinf_off, dinf_size, stbl_off, stbl_size;
      size_t stsd_off, stsd_size;
      uint32_t handler, track_id, timescale;

      if (m->track_count >= MP4_MAX_TRACKS)
        return -1;
      tr = &m->tracks[m->track_count];

      if (mp4_find_child(m->moov, off, size, FOURCC('t', 'k', 'h', 'd'), &tkhd_off, &tkhd_size) != 0)
        return -1;
      if (mp4_find_child(m->moov, off, size, FOURCC('m', 'd', 'i', 'a'), &mdia_off, &mdia_size) != 0)
        return -1;
      if (mp4_find_child(m->moov, mdia_off, mdia_size, FOURCC('m', 'd', 'h', 'd'), &mdhd_off, &mdhd_size) != 0)
        return -1;
      if (mp4_find_child(m->moov, mdia_off, mdia_size, FOURCC('h', 'd', 'l', 'r'), &hdlr_off, &hdlr_size) != 0)
        return -1;
      if (mp4_find_child(m->moov, mdia_off, mdia_size, FOURCC('m', 'i', 'n', 'f'), &minf_off, &minf_size) != 0)
        return -1;
      if (mp4_find_child(m->moov, minf_off, minf_size, FOURCC('d', 'i', 'n', 'f'), &dinf_off, &dinf_size) != 0)
        return -1;
      if (mp4_find_child(m->moov, minf_off, minf_size, FOURCC('s', 't', 'b', 'l'), &stbl_off, &stbl_size) != 0)
        return -1;
      if (mp4_find_child(m->moov, stbl_off, stbl_size, FOURCC('s', 't', 's', 'd'), &stsd_off, &stsd_size) != 0)
        return -1;
      if (mp4_find_child(m->moov, minf_off, minf_size, FOURCC('v', 'm', 'h', 'd'), &media_off, &media_size) != 0) {
        if (mp4_find_child(m->moov, minf_off, minf_size, FOURCC('s', 'm', 'h', 'd'), &media_off, &media_size) != 0)
          return -1;
      }
      if (hdlr_size < 20)
        return -1;

      track_id = m->moov[tkhd_off + 8] == 1 ? mp4_r32(m->moov + tkhd_off + 28) : mp4_r32(m->moov + tkhd_off + 20);
      timescale = mp4_mdhd_timescale(m->moov + mdhd_off);
      handler = mp4_r32(m->moov + hdlr_off + 16);
      if (timescale == 0)
        return -1;

      memset(tr, 0, sizeof(*tr));
      tr->track_id = track_id;
      tr->timescale = timescale;
      tr->handler = handler;
      tr->tkhd_off = tkhd_off;
      tr->tkhd_size = tkhd_size;
      tr->mdhd_off = mdhd_off;
      tr->mdhd_size = mdhd_size;
      tr->hdlr_off = hdlr_off;
      tr->hdlr_size = hdlr_size;
      tr->media_off = media_off;
      tr->media_size = media_size;
      tr->dinf_off = dinf_off;
      tr->dinf_size = dinf_size;
      tr->stsd_off = stsd_off;
      tr->stsd_size = stsd_size;
      m->track_count++;
    }
  }

  return m->movie_timescale != 0 && m->track_count > 0 ? 0 : -1;
}

static int mp4_track_add_sample(mp4_track_t *tr, const mp4_sample_t *sample) {
  if (tr->sample_count == tr->sample_cap) {
    size_t new_cap = tr->sample_cap ? tr->sample_cap * 2 : 1024;
    mp4_sample_t *p;
    if (new_cap > SIZE_MAX / sizeof(*p))
      return -1;
    p = realloc(tr->samples, new_cap * sizeof(*p));
    if (!p)
      return -1;
    tr->samples = p;
    tr->sample_cap = new_cap;
  }
  tr->samples[tr->sample_count++] = *sample;
  return 0;
}

static int mp4_track_index(download_mp4_t *m, uint32_t track_id) {
  for (int i = 0; i < m->track_count; i++) {
    if (m->tracks[i].track_id == track_id)
      return i;
  }
  return -1;
}

static int mp4_parse_moof(download_mp4_t *m, const uint8_t *buf, size_t len, uint64_t moof_start) {
  size_t child_pos, traf_off, traf_size;
  uint32_t type;
  int r;

  if (len < 8 || mp4_r32(buf + 4) != FOURCC('m', 'o', 'o', 'f'))
    return -1;

  child_pos = mp4_box_header_size(buf);
  while (child_pos < len) {
    r = mp4_next_box(buf, len, &child_pos, &traf_off, &traf_size, &type);
    if (r <= 0)
      return -1;
    if (type != FOURCC('t', 'r', 'a', 'f'))
      continue;

    {
      size_t p = traf_off + mp4_box_header_size(buf + traf_off);
      size_t end = traf_off + traf_size;
      size_t tfhd_off = 0, tfhd_size = 0;
      uint32_t tfhd_flags = 0;
      uint32_t track_id = 0;
      uint64_t base_offset = moof_start;
      uint32_t def_duration = 0;
      uint32_t def_size = 0;
      uint32_t def_flags = 0;
      int have_tfhd = 0;

      /* Locate tfhd first. */
      while (p < end) {
        size_t off, size;
        uint32_t t;
        r = mp4_next_box(buf, end, &p, &off, &size, &t);
        if (r <= 0)
          return -1;
        if (t == FOURCC('t', 'f', 'h', 'd')) {
          tfhd_off = off;
          tfhd_size = size;
          have_tfhd = 1;
          break;
        }
      }
      if (!have_tfhd || tfhd_size < 16)
        return -1;

      {
        const uint8_t *tfhd = buf + tfhd_off;
        size_t q = mp4_box_header_size(tfhd);
        size_t end_tfhd = tfhd_size;
        tfhd_flags = mp4_r32(tfhd + q) & 0xffffff;
        q += 4;
        if (q + 4 > end_tfhd)
          return -1;
        track_id = mp4_r32(tfhd + q);
        q += 4;
        if (tfhd_flags & 0x1) {
          if (q + 8 > end_tfhd)
            return -1;
          base_offset = mp4_r64(tfhd + q);
          q += 8;
        }
        if (tfhd_flags & 0x2)
          q += 4;
        if (tfhd_flags & 0x8) {
          if (q + 4 > end_tfhd)
            return -1;
          def_duration = mp4_r32(tfhd + q);
          q += 4;
        }
        if (tfhd_flags & 0x10) {
          if (q + 4 > end_tfhd)
            return -1;
          def_size = mp4_r32(tfhd + q);
          q += 4;
        }
        if (tfhd_flags & 0x20) {
          if (q + 4 > end_tfhd)
            return -1;
          def_flags = mp4_r32(tfhd + q);
          q += 4;
        }
      }

      {
        int track_idx = mp4_track_index(m, track_id);
        size_t q = traf_off + mp4_box_header_size(buf + traf_off);
        size_t end_traf = traf_off + traf_size;
        if (track_idx < 0)
          return -1;

        while (q < end_traf) {
          size_t trun_off, trun_size;
          uint32_t t;
          r = mp4_next_box(buf, end_traf, &q, &trun_off, &trun_size, &t);
          if (r <= 0)
            return -1;
          if (t != FOURCC('t', 'r', 'u', 'n'))
            continue;

          {
            const uint8_t *trun = buf + trun_off;
            size_t tp = mp4_box_header_size(trun);
            uint32_t trun_flags;
            uint32_t sample_count;
            int32_t data_offset = 0;
            uint32_t first_flags = 0;
            int has_first_flags = 0;
            int has_data_offset = 0;
            uint64_t next_offset;
            mp4_track_t *tr = &m->tracks[track_idx];
            size_t range_start = tr->sample_count;
            mp4_pending_t *pending;

            if (tp + 8 > trun_size)
              return -1;
            trun_flags = mp4_r32(trun + tp) & 0xffffff;
            sample_count = mp4_r32(trun + tp + 4);
            tp += 8;
            if (sample_count > 10000000u)
              return -1;
            if (trun_flags & 0x1) {
              if (tp + 4 > trun_size)
                return -1;
              data_offset = (int32_t)mp4_r32(trun + tp);
              tp += 4;
              has_data_offset = 1;
            }
            if (trun_flags & 0x4) {
              if (tp + 4 > trun_size)
                return -1;
              first_flags = mp4_r32(trun + tp);
              tp += 4;
              has_first_flags = 1;
            }
            if (!has_data_offset)
              return -1;
            if (base_offset > UINT64_MAX - (uint64_t)(int64_t)data_offset)
              return -1;
            next_offset = base_offset + (uint64_t)(int64_t)data_offset;

            if (m->pending_count >= MP4_MAX_PENDING_RANGES)
              return -1;
            pending = &m->pending[m->pending_count];

            for (uint32_t i = 0; i < sample_count; i++) {
              uint32_t duration = def_duration;
              uint32_t size = def_size;
              uint32_t flags = def_flags;
              int32_t cto = 0;
              mp4_sample_t s;

              if (trun_flags & 0x100) {
                if (tp + 4 > trun_size)
                  return -1;
                duration = mp4_r32(trun + tp);
                tp += 4;
              }
              if (trun_flags & 0x200) {
                if (tp + 4 > trun_size)
                  return -1;
                size = mp4_r32(trun + tp);
                tp += 4;
              }
              if (trun_flags & 0x400) {
                if (tp + 4 > trun_size)
                  return -1;
                flags = mp4_r32(trun + tp);
                tp += 4;
              }
              if (trun_flags & 0x800) {
                if (tp + 4 > trun_size)
                  return -1;
                cto = (int32_t)mp4_r32(trun + tp);
                tp += 4;
              }
              if (i == 0 && has_first_flags)
                flags = first_flags;
              if (size == 0)
                return -1;

              s.offset = next_offset;
              s.size = size;
              s.duration = duration;
              s.cto = cto;
              s.flags = flags;
              if (mp4_track_add_sample(tr, &s) != 0)
                return -1;
              tr->duration_sum += duration;
              next_offset += size;
            }

            pending->track = track_idx;
            pending->start = range_start;
            pending->count = sample_count;
            m->pending_count++;
          }
        }
      }
    }
  }
  return 0;
}

static int mp4_write(download_mp4_t *m, const uint8_t *data, size_t len) {
  if (len == 0)
    return 0;
  if (m->write(m->write_ctx, data, len) != 0) {
    m->failed = 1;
    return -1;
  }
  m->output_pos += len;
  return 0;
}

static void mp4_apply_pending(download_mp4_t *m, uint64_t input_payload_start, uint64_t output_payload_start) {
  for (int i = 0; i < m->pending_count; i++) {
    mp4_track_t *tr = &m->tracks[m->pending[i].track];
    for (size_t j = 0; j < m->pending[i].count; j++) {
      mp4_sample_t *s = &tr->samples[m->pending[i].start + j];
      s->offset = output_payload_start + (s->offset - input_payload_start);
    }
  }
  m->pending_count = 0;
}

static int mp4_handle_header(download_mp4_t *m) {
  uint64_t size = mp4_r32(m->hdr);
  size_t header = 8;
  uint32_t type = mp4_r32(m->hdr + 4);

  if (size == 1) {
    size = mp4_r64(m->hdr + 8);
    header = 16;
  }
  if (size < header)
    return -1;
  m->box_size = size;
  m->box_type = type;
  m->box_header_size = header;
  m->payload_remaining = size - header;
  m->box_buf.len = 0;

  if (type == FOURCC('f', 't', 'y', 'p') || type == FOURCC('m', 'o', 'o', 'v') ||
      type == FOURCC('m', 'o', 'o', 'f')) {
    size_t limit;

    if (type == FOURCC('f', 't', 'y', 'p'))
      limit = MP4_MAX_FTYP_SIZE;
    else if (type == FOURCC('m', 'o', 'o', 'v'))
      limit = MP4_MAX_MOOV_SIZE;
    else
      limit = MP4_MAX_MOOF_SIZE;
    if (size > limit)
      return -1;
    if (mp4_buf_reserve(&m->box_buf, (size_t)size) != 0)
      return -1;
    if (mp4_buf_append(&m->box_buf, m->hdr, header) != 0)
      return -1;
    m->small_remaining = size - header;
    m->state = MP4_STATE_SMALL_BOX;
    return 0;
  }

  if (type == FOURCC('m', 'd', 'a', 't')) {
    uint64_t in_payload = m->input_pos;
    uint64_t out_payload = m->output_pos + header;
    mp4_apply_pending(m, in_payload, out_payload);
    if (mp4_write(m, m->hdr, header) != 0)
      return -1;
    m->state = MP4_STATE_MDAT;
    return 0;
  }

  m->state = MP4_STATE_SKIP;
  return 0;
}

static int mp4_complete_small_box(download_mp4_t *m) {
  if (m->box_type == FOURCC('f', 't', 'y', 'p')) {
    if (mp4_write(m, m->box_buf.data, m->box_buf.len) != 0)
      return -1;
  } else if (m->box_type == FOURCC('m', 'o', 'o', 'v')) {
    uint8_t *copy = malloc(m->box_buf.len);
    if (!copy)
      return -1;
    memcpy(copy, m->box_buf.data, m->box_buf.len);
    free(m->moov);
    m->moov = copy;
    m->moov_len = m->box_buf.len;
    m->have_moov = 1;
    if (mp4_parse_init(m) != 0)
      return -1;
  } else if (m->box_type == FOURCC('m', 'o', 'o', 'f')) {
    if (!m->have_moov)
      return -1;
    if (mp4_parse_moof(m, m->box_buf.data, m->box_buf.len, m->box_start) != 0)
      return -1;
  }
  m->state = MP4_STATE_HEADER;
  m->hdr_fill = 0;
  m->box_start = m->input_pos;
  return 0;
}

int download_mp4_feed(download_mp4_t *m, const uint8_t *data, size_t len) {
  size_t pos = 0;

  if (!m || !data || m->failed || m->finished)
    return -1;

  while (pos < len && !m->failed) {
    if (m->state == MP4_STATE_HEADER) {
      size_t need = m->hdr_fill < 8 ? 8 : 16;
      size_t take = need - m->hdr_fill;
      if (take > len - pos)
        take = len - pos;
      if (take > 0) {
        memcpy(m->hdr + m->hdr_fill, data + pos, take);
        m->hdr_fill += take;
        m->input_pos += take;
        pos += take;
      }
      if (m->hdr_fill >= 8) {
        if (mp4_r32(m->hdr) == 1 && m->hdr_fill < 16)
          continue;
        if (mp4_handle_header(m) != 0) {
          m->failed = 1;
          break;
        }
        m->hdr_fill = 0;
        continue;
      }
    } else if (m->state == MP4_STATE_SMALL_BOX) {
      size_t take = (size_t)((uint64_t)(len - pos) < m->small_remaining ? (len - pos) : m->small_remaining);
      if (mp4_buf_append(&m->box_buf, data + pos, take) != 0) {
        m->failed = 1;
        break;
      }
      m->small_remaining -= take;
      m->input_pos += take;
      pos += take;
      if (m->small_remaining == 0) {
        if (mp4_complete_small_box(m) != 0) {
          m->failed = 1;
          break;
        }
      }
    } else if (m->state == MP4_STATE_MDAT) {
      size_t take = (size_t)((uint64_t)(len - pos) < m->payload_remaining ? (len - pos) : m->payload_remaining);
      if (mp4_write(m, data + pos, take) != 0)
        break;
      m->payload_remaining -= take;
      m->input_pos += take;
      pos += take;
      if (m->payload_remaining == 0) {
        m->state = MP4_STATE_HEADER;
        m->hdr_fill = 0;
        m->box_start = m->input_pos;
      }
    } else { /* skip */
      size_t take = (size_t)((uint64_t)(len - pos) < m->payload_remaining ? (len - pos) : m->payload_remaining);
      m->payload_remaining -= take;
      m->input_pos += take;
      pos += take;
      if (m->payload_remaining == 0) {
        m->state = MP4_STATE_HEADER;
        m->hdr_fill = 0;
        m->box_start = m->input_pos;
      }
    }
  }

  return m->failed ? -1 : 0;
}

static int mp4_append_patched_box(mp4_buf_t *out, const uint8_t *box, size_t size, int kind, uint64_t ticks) {
  size_t start = out->len;
  uint8_t version;

  if (mp4_buf_append(out, box, size) != 0)
    return -1;
  if (size < 32)
    return 0;
  version = out->data[start + 8];

  if (kind == 0) { /* mvhd */
    if (version == 1) {
      if (size >= 40)
        mp4_w64(out->data + start + 32, ticks);
    } else if (size >= 28) {
      mp4_w32(out->data + start + 24, ticks > UINT32_MAX ? UINT32_MAX : (uint32_t)ticks);
    }
  } else if (kind == 1) { /* tkhd */
    if (version == 1) {
      if (size >= 44)
        mp4_w64(out->data + start + 36, ticks);
    } else if (size >= 32) {
      mp4_w32(out->data + start + 28, ticks > UINT32_MAX ? UINT32_MAX : (uint32_t)ticks);
    }
  } else { /* mdhd */
    if (version == 1) {
      if (size >= 40)
        mp4_w64(out->data + start + 32, ticks);
    } else if (size >= 28) {
      mp4_w32(out->data + start + 24, ticks > UINT32_MAX ? UINT32_MAX : (uint32_t)ticks);
    }
  }
  return 0;
}

static int mp4_build_stbl(download_mp4_t *m, mp4_track_t *tr, mp4_buf_t *out) {
  mp4_buf_t p = {0};
  uint32_t entries;
  uint64_t max_offset = 0;
  int have_ctts = 0;

  if (mp4_buf_append(out, m->moov + tr->stsd_off, tr->stsd_size) != 0)
    return -1;

  /* stts */
  p.len = 0;
  if (mp4_buf_append_u32(&p, 0) != 0 || mp4_buf_append_u32(&p, 0) != 0)
    goto fail;
  entries = 0;
  for (size_t i = 0; i < tr->sample_count;) {
    uint32_t count = 1;
    uint32_t delta = tr->samples[i].duration;
    while (i + count < tr->sample_count && tr->samples[i + count].duration == delta)
      count++;
    if (mp4_buf_append_u32(&p, count) != 0 || mp4_buf_append_u32(&p, delta) != 0)
      goto fail;
    entries++;
    i += count;
  }
  mp4_w32(p.data + 4, entries);
  if (mp4_append_box(out, FOURCC('s', 't', 't', 's'), p.data, p.len) != 0)
    goto fail;

  for (size_t i = 0; i < tr->sample_count; i++) {
    if (tr->samples[i].cto != 0) {
      have_ctts = 1;
      break;
    }
  }
  if (have_ctts) {
    int negative = 0;
    p.len = 0;
    if (mp4_buf_append_u32(&p, 0) != 0 || mp4_buf_append_u32(&p, 0) != 0)
      goto fail;
    entries = 0;
    for (size_t i = 0; i < tr->sample_count;) {
      uint32_t count = 1;
      int32_t v = tr->samples[i].cto;
      if (v < 0)
        negative = 1;
      while (i + count < tr->sample_count && tr->samples[i + count].cto == v)
        count++;
      if (mp4_buf_append_u32(&p, count) != 0 || mp4_buf_append_u32(&p, (uint32_t)v) != 0)
        goto fail;
      entries++;
      i += count;
    }
    if (negative)
      p.data[0] = 1;
    mp4_w32(p.data + 4, entries);
    if (mp4_append_box(out, FOURCC('c', 't', 't', 's'), p.data, p.len) != 0)
      goto fail;
  }

  /* stsc: one chunk per sample */
  p.len = 0;
  if (mp4_buf_append_u32(&p, 0) != 0 || mp4_buf_append_u32(&p, 1) != 0 || mp4_buf_append_u32(&p, 1) != 0 ||
      mp4_buf_append_u32(&p, 1) != 0 || mp4_buf_append_u32(&p, 1) != 0)
    goto fail;
  if (mp4_append_box(out, FOURCC('s', 't', 's', 'c'), p.data, p.len) != 0)
    goto fail;

  /* stsz */
  p.len = 0;
  if (mp4_buf_append_u32(&p, 0) != 0 || mp4_buf_append_u32(&p, 0) != 0 ||
      mp4_buf_append_u32(&p, (uint32_t)tr->sample_count) != 0)
    goto fail;
  for (size_t i = 0; i < tr->sample_count; i++) {
    if (mp4_buf_append_u32(&p, tr->samples[i].size) != 0)
      goto fail;
    if (tr->samples[i].offset > max_offset)
      max_offset = tr->samples[i].offset;
  }
  if (mp4_append_box(out, FOURCC('s', 't', 's', 'z'), p.data, p.len) != 0)
    goto fail;

  /* stco or co64 */
  p.len = 0;
  if (mp4_buf_append_u32(&p, 0) != 0 || mp4_buf_append_u32(&p, (uint32_t)tr->sample_count) != 0)
    goto fail;
  if (max_offset > UINT32_MAX) {
    for (size_t i = 0; i < tr->sample_count; i++) {
      uint8_t tmp[8];
      mp4_w64(tmp, tr->samples[i].offset);
      if (mp4_buf_append(&p, tmp, sizeof(tmp)) != 0)
        goto fail;
    }
    if (mp4_append_box(out, FOURCC('c', 'o', '6', '4'), p.data, p.len) != 0)
      goto fail;
  } else {
    for (size_t i = 0; i < tr->sample_count; i++) {
      if (mp4_buf_append_u32(&p, (uint32_t)tr->samples[i].offset) != 0)
        goto fail;
    }
    if (mp4_append_box(out, FOURCC('s', 't', 'c', 'o'), p.data, p.len) != 0)
      goto fail;
  }

  if (tr->handler == FOURCC('v', 'i', 'd', 'e')) {
    size_t sync_count = 0;
    for (size_t i = 0; i < tr->sample_count; i++) {
      if ((tr->samples[i].flags & 0x00010000u) == 0)
        sync_count++;
    }
    if (sync_count > 0 && sync_count < tr->sample_count) {
      p.len = 0;
      if (mp4_buf_append_u32(&p, 0) != 0 || mp4_buf_append_u32(&p, (uint32_t)sync_count) != 0)
        goto fail;
      for (size_t i = 0; i < tr->sample_count; i++) {
        if ((tr->samples[i].flags & 0x00010000u) == 0) {
          if (mp4_buf_append_u32(&p, (uint32_t)(i + 1)) != 0)
            goto fail;
        }
      }
      if (mp4_append_box(out, FOURCC('s', 't', 's', 's'), p.data, p.len) != 0)
        goto fail;
    }
  }

  mp4_buf_free(&p);
  return 0;

fail:
  mp4_buf_free(&p);
  return -1;
}

static int mp4_build_moov(download_mp4_t *m, mp4_buf_t *out) {
  mp4_buf_t moov_payload = {0};
  uint64_t movie_duration = 0;
  int any_samples = 0;

  for (int i = 0; i < m->track_count; i++) {
    mp4_track_t *tr = &m->tracks[i];
    if (tr->sample_count > 0) {
      uint64_t ticks = (tr->duration_sum * m->movie_timescale + tr->timescale / 2) / tr->timescale;
      if (ticks > movie_duration)
        movie_duration = ticks;
      any_samples = 1;
    }
  }
  if (!any_samples && m->duration_seconds > 0)
    movie_duration = (uint64_t)m->duration_seconds * m->movie_timescale;

  if (mp4_append_patched_box(&moov_payload, m->moov + m->mvhd_off, m->mvhd_size, 0, movie_duration) != 0)
    goto fail;

  for (int i = 0; i < m->track_count; i++) {
    mp4_track_t *tr = &m->tracks[i];
    mp4_buf_t trak = {0}, mdia = {0}, minf = {0}, stbl = {0}, tmp = {0};
    uint64_t track_duration = tr->duration_sum;
    if (track_duration == 0 && m->duration_seconds > 0)
      track_duration = (uint64_t)m->duration_seconds * tr->timescale;

    if (mp4_build_stbl(m, tr, &stbl) != 0)
      goto fail_trak;

    if (mp4_buf_append(&minf, m->moov + tr->media_off, tr->media_size) != 0 ||
        mp4_buf_append(&minf, m->moov + tr->dinf_off, tr->dinf_size) != 0)
      goto fail_trak;
    if (mp4_append_box(&minf, FOURCC('s', 't', 'b', 'l'), stbl.data, stbl.len) != 0)
      goto fail_trak;

    if (mp4_append_patched_box(&mdia, m->moov + tr->mdhd_off, tr->mdhd_size, 2, track_duration) != 0 ||
        mp4_buf_append(&mdia, m->moov + tr->hdlr_off, tr->hdlr_size) != 0 ||
        mp4_append_box(&mdia, FOURCC('m', 'i', 'n', 'f'), minf.data, minf.len) != 0)
      goto fail_trak;

    if (mp4_append_patched_box(&trak, m->moov + tr->tkhd_off, tr->tkhd_size, 1, movie_duration) != 0 ||
        mp4_append_box(&trak, FOURCC('m', 'd', 'i', 'a'), mdia.data, mdia.len) != 0)
      goto fail_trak;

    if (mp4_append_box(&moov_payload, FOURCC('t', 'r', 'a', 'k'), trak.data, trak.len) != 0)
      goto fail_trak;

    mp4_buf_free(&stbl);
    mp4_buf_free(&minf);
    mp4_buf_free(&mdia);
    mp4_buf_free(&trak);
    mp4_buf_free(&tmp);
    continue;

  fail_trak:
    mp4_buf_free(&stbl);
    mp4_buf_free(&minf);
    mp4_buf_free(&mdia);
    mp4_buf_free(&trak);
    mp4_buf_free(&tmp);
    goto fail;
  }

  if (mp4_append_box(out, FOURCC('m', 'o', 'o', 'v'), moov_payload.data, moov_payload.len) != 0)
    goto fail;
  mp4_buf_free(&moov_payload);
  return 0;

fail:
  mp4_buf_free(&moov_payload);
  return -1;
}

int download_mp4_finish(download_mp4_t *m) {
  mp4_buf_t moov = {0};

  if (!m || m->failed || m->finished)
    return -1;
  if (!m->have_moov || m->state != MP4_STATE_HEADER || m->pending_count != 0)
    return -1;
  if (mp4_build_moov(m, &moov) != 0) {
    mp4_buf_free(&moov);
    return -1;
  }
  if (mp4_write(m, moov.data, moov.len) != 0) {
    mp4_buf_free(&moov);
    return -1;
  }
  mp4_buf_free(&moov);
  m->finished = 1;
  return 0;
}

download_mp4_t *download_mp4_create(long duration_seconds, download_mp4_write_fn write, void *write_ctx) {
  download_mp4_t *m = calloc(1, sizeof(*m));
  if (!m)
    return NULL;
  m->duration_seconds = duration_seconds;
  m->write = write;
  m->write_ctx = write_ctx;
  m->state = MP4_STATE_HEADER;
  return m;
}

void download_mp4_destroy(download_mp4_t *m) {
  if (!m)
    return;
  mp4_buf_free(&m->box_buf);
  free(m->moov);
  for (int i = 0; i < m->track_count; i++)
    free(m->tracks[i].samples);
  free(m);
}
