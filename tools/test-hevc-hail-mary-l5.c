/*
 * Check authored L5 independently of the HEVC tap and Kodi's effective offsets.
 * Build with FFmpeg 8 libavformat, libavcodec and libavutil. Pass the original
 * P7 MEL remux or a video-only excerpt retaining its original timestamps
 * (ffmpeg -ss 420 -copyts -i INPUT -to 482 -map 0:v:0 -c copy -avoid_negative_ts
 * disabled section.mkv). See test-hevc-live-borders.py for the luma comparison.
 */
#include <inttypes.h>
#include <stdio.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dovi_meta.h>

static int check_frame(const AVFrame* frame, int64_t ms)
{
  const AVFrameSideData* side = av_frame_get_side_data(frame, AV_FRAME_DATA_DOVI_METADATA);
  if (!side || frame->width != 3840 || frame->height != 2160)
    return 0;
  const AVDOVIMetadata* metadata = (const AVDOVIMetadata*)side->data;
  const AVDOVIRpuDataHeader* header = av_dovi_get_header(metadata);
  if (!header->el_spatial_resampling_filter_flag || header->disable_residual_flag)
    return 0;
  const AVDOVIDataMapping* mapping = av_dovi_get_mapping(metadata);
  for (int i = 0; i < 3; ++i)
  {
    const AVDOVINLQParams* nlq = &mapping->nlq[i];
    if (nlq->nlq_offset || nlq->vdr_in_max != 8388608 || nlq->linear_deadzone_slope ||
        nlq->linear_deadzone_threshold)
      return 0;
  }

  int count = 0;
  for (int i = 0; i < metadata->num_ext_blocks; ++i)
  {
    const AVDOVIDmData* block = av_dovi_get_ext(metadata, i);
    if (block->level != 5)
      continue;
    if (block->l5.top_offset != 276 || block->l5.bottom_offset != 276 ||
        block->l5.left_offset || block->l5.right_offset)
      return 0;
    ++count;
  }
  // A missing block and an authored all-zero block are distinct.
  return count == (ms >= 477519);
}

int main(int argc, char** argv)
{
  AVFormatContext* input = NULL;
  AVCodecContext* decoder = NULL;
  AVPacket* packet = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  int result = 1, before = 0, after = 0;
  if (argc != 2 || !packet || !frame || avformat_open_input(&input, argv[1], NULL, NULL) < 0 ||
      avformat_find_stream_info(input, NULL) < 0)
    goto done;

  const int video = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
  if (video < 0 || input->streams[video]->codecpar->codec_id != AV_CODEC_ID_HEVC)
    goto done;
  const AVRational timebase = input->streams[video]->time_base;
  decoder = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_HEVC));
  if (!decoder || avcodec_parameters_to_context(decoder, input->streams[video]->codecpar) < 0)
    goto done;
  decoder->thread_count = 8;
  if (avcodec_open2(decoder, NULL, NULL) < 0)
    goto done;
  if (input->start_time < 400 * AV_TIME_BASE &&
      av_seek_frame(input, video, av_rescale_q(420, (AVRational){1, 1}, timebase),
                    AVSEEK_FLAG_BACKWARD) < 0)
    goto done;

  int64_t previous = -1;
  for (;;)
  {
    int status = av_read_frame(input, packet);
    if (status < 0 && status != AVERROR_EOF)
      goto done;
    if (status >= 0 && packet->stream_index != video)
    {
      av_packet_unref(packet);
      continue;
    }
    if (avcodec_send_packet(decoder, status < 0 ? NULL : packet) < 0)
      goto done;
    av_packet_unref(packet);
    while ((status = avcodec_receive_frame(decoder, frame)) >= 0)
    {
      const int64_t ms = av_rescale_q(frame->pts, timebase, (AVRational){1, 1000});
      if (ms >= 480000)
        goto verify;
      if (ms < 425000)
        continue;
      if ((previous >= 0 && (ms - previous < 41 || ms - previous > 42)) ||
          (ms >= 477519 && !after && ms != 477519) || !check_frame(frame, ms))
      {
        fprintf(stderr, "Unexpected P7 MEL metadata at %" PRId64 " ms\n", ms);
        goto done;
      }
      previous = ms;
      if (ms < 477519)
        ++before;
      else
        ++after;
    }
    if (status == AVERROR_EOF)
      break;
    if (status != AVERROR(EAGAIN))
      goto done;
  }
verify:
  printf("P7 MEL frames without L5: %d, with L5 T/B 276 and L/R 0: %d\n", before, after);
  result = before != 1259 || after != 60;
done:
  if (result)
    fprintf(stderr, "Expected 1259 P7 MEL frames without L5 followed by 60 scope frames.\n");
  av_frame_free(&frame);
  av_packet_free(&packet);
  avcodec_free_context(&decoder);
  avformat_close_input(&input);
  return result;
}
