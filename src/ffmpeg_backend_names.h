#ifndef FMD_FFMPEG_BACKEND_NAMES_H
#define FMD_FFMPEG_BACKEND_NAMES_H

/* The FFmpeg-dependent sources are compiled against one set of headers per ABI. */
#define FMD_BACKEND_NAME_JOIN(name, abi) name##_##abi
#define FMD_BACKEND_NAME_EXPAND(name, abi) FMD_BACKEND_NAME_JOIN(name, abi)
#define FMD_BACKEND_NAME(name) FMD_BACKEND_NAME_EXPAND(name, FMD_FFMPEG_BACKEND)

#define fmd_mux FMD_BACKEND_NAME(fmd_mux)
#define fmd_check_output_options FMD_BACKEND_NAME(fmd_check_output_options)
#define fmd_check_subtitle_output FMD_BACKEND_NAME(fmd_check_subtitle_output)
#define fmd_valid_codec_parameters FMD_BACKEND_NAME(fmd_valid_codec_parameters)
#define fmd_valid_cover_art FMD_BACKEND_NAME(fmd_valid_cover_art)
#define fmd_valid_attachment FMD_BACKEND_NAME(fmd_valid_attachment)
#define fmd_supports_cenc_keys FMD_BACKEND_NAME(fmd_supports_cenc_keys)
#define fmd_configure_output FMD_BACKEND_NAME(fmd_configure_output)
#define fmd_output_options FMD_BACKEND_NAME(fmd_output_options)
#define fmd_configure_track_output FMD_BACKEND_NAME(fmd_configure_track_output)
#define fmd_subtitle_encoder_name FMD_BACKEND_NAME(fmd_subtitle_encoder_name)
#define fmd_open_subtitle_transcoder FMD_BACKEND_NAME(fmd_open_subtitle_transcoder)
#define fmd_close_subtitle_transcoder FMD_BACKEND_NAME(fmd_close_subtitle_transcoder)
#define fmd_convert_subtitle_packet FMD_BACKEND_NAME(fmd_convert_subtitle_packet)

#endif
