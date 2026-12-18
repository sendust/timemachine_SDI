std::shared_ptr<Decoded> decode_segment(const Seg& s, std::string& err) {
  thread_local SwsContext* sws = nullptr;
  Ctx x;
  if (avformat_open_input(&x.fc, s.path.c_str(), nullptr, nullptr) < 0) { err = "open failed"; return nullptr; }
  x.fc->probesize = 2 << 20;
  if (avformat_find_stream_info(x.fc, nullptr) < 0) { err = "no stream info"; return nullptr; }
  int vi = av_find_best_stream(x.fc, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  int ai = av_find_best_stream(x.fc, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  if (vi < 0) { err = "no video"; return nullptr; }
  x.vc = open_dec(x.fc->streams[vi], 4);
  if (!x.vc) { err = "video decoder"; return nullptr; }
  if (ai >= 0) x.ac = open_dec(x.fc->streams[ai], 1);

  auto d = std::make_shared<Decoded>();
  int64_t aw = 0;
  d->first = s.first;
  d->video.resize(size_t(s.n) * FRAME_BYTES);
  int64_t v0 = AV_NOPTS_VALUE, a0 = AV_NOPTS_VALUE;
  AVRational vtb = x.fc->streams[vi]->time_base;
  AVRational atb = ai >= 0 ? x.fc->streams[ai]->time_base : AVRational{1, 48000};

  auto drain_video = [&]() {
    while (avcodec_receive_frame(x.vc, x.fr) == 0) {
      if (v0 == AV_NOPTS_VALUE) v0 = x.fr->best_effort_timestamp;
      if (d->n < s.n) {
        sws = sws_getCachedContext(sws, x.fr->width, x.fr->height, AVPixelFormat(x.fr->format), W, H,
                                   AV_PIX_FMT_UYVY422, SWS_POINT, nullptr, nullptr, nullptr);
        uint8_t* dst[1] = {d->video.data() + size_t(d->n) * FRAME_BYTES};
        int ls[1] = {ROW};
        if (x.fr->width == W && x.fr->height == H)
          sws_scale(sws, x.fr->data, x.fr->linesize, 0, H, dst, ls);
        d->n++;
      }
      av_frame_unref(x.fr);
    }
  };
  auto drain_audio = [&]() {
    while (x.ac && avcodec_receive_frame(x.ac, x.fr) == 0) {
      if (a0 == AV_NOPTS_VALUE) a0 = x.fr->best_effort_timestamp;
      append_audio(*d, x.fr, aw, true);
      av_frame_unref(x.fr);
    }
  };

  while (av_read_frame(x.fc, x.pkt) >= 0) {
    if (x.pkt->stream_index == vi) { avcodec_send_packet(x.vc, x.pkt); drain_video(); }
    else if (x.pkt->stream_index == ai && x.ac) { avcodec_send_packet(x.ac, x.pkt); drain_audio(); }
    av_packet_unref(x.pkt);
  }
  avcodec_send_packet(x.vc, nullptr);
  drain_video();
  if (x.ac) { avcodec_send_packet(x.ac, nullptr); drain_audio(); }

  if (d->n == 0) { err = "no frames decoded"; return nullptr; }
  if (d->n < s.n) {   // keep the frame grid: repeat the last good picture
    for (int i = d->n; i < s.n; i++)
      memcpy(d->video.data() + size_t(i) * FRAME_BYTES, d->frame(d->n - 1), FRAME_BYTES);
    err = "short segment " + std::to_string(d->n) + "/" + std::to_string(s.n);
    d->n = s.n;
  }
  // audio position: first sample sits (a0 - v0) after frame `first`
  d->na = aw;
  if (a0 != AV_NOPTS_VALUE && v0 != AV_NOPTS_VALUE) {
    int64_t a_in_v = av_rescale_q(a0, atb, vtb);
    double dt = double(wrap_diff(a_in_v, v0)) * av_q2d(vtb);
    d->abase = sample_of_idx(s.first) + llround(dt * 48000.0);
  } else {
    d->abase = sample_of_idx(s.first);
    d->na = 0;
  }
  return d;
}
