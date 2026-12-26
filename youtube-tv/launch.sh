#!/bin/sh
# YouTube's TV app in WPE Browser, which is in the folder WPE next to this one. These win over the browser's own settings.conf.
export WPE_TSP_CONTROLS=gamepad
export WPE_TSP_USER_AGENT=desktop
export WPE_TSP_SCALE=1
export WPE_TSP_AD_BLOCK=0
export WPE_TSP_WEBGL=0
export WPE_TSP_PLAY_YOUTUBE_IN_MPV=0
# Page layers drawn on the GPU show bright patches on the Smart Pro S.
export WEBKIT_SKIA_ENABLE_CPU_RENDERING=1
# The hardware decoder plays H.264 only. Without VP9, YouTube sends that.
export GST_PLUGIN_FEATURE_RANK=avdec_vp9:NONE
exec "$(dirname "$(readlink -f "$0")")/../WPE/launch.sh" https://www.youtube.com/tv
