# The sound device PipeWire plays and records through on Rach2. Its devices
# are OSS, /dev/dsp, and WirePlumber finds none but ALSA's, so the two ends are
# named here, through alsa-lib's plugin that is an ALSA device over an OSS one.
{
  config,
  lib,
  pkgs,
  ...
}:
let
  plugins = "${pkgs.alsa-plugins}/lib/alsa-lib";
  node = args: {
    factory = "adapter";
    # A machine without a sound device starts PipeWire all the same.
    flags = [ "nofail" ];
    args = {
      "api.alsa.path" = "rach2";
      # The plugin has no buffer to map. PipeWire keeps time by its own timers
      # and not by the device's poll, which has room for a period long before
      # PipeWire wants to write one, so that it would spin.
      "api.alsa.disable-mmap" = true;
      "api.alsa.disable-tsched" = false;
      "api.alsa.period-size" = 1024;
      "api.alsa.period-num" = 16;
      # The kernel's mixer takes some 1120 frames at a time, so what is queued
      # falls in steps. PipeWire keeps two of them beyond what it writes.
      "api.alsa.headroom" = 2048;
      # A pause would stop the device between two sounds; after five seconds
      # of silence WirePlumber closes it.
      "node.pause-on-idle" = false;
      "audio.format" = "S16LE";
      "audio.rate" = 48000;
      "audio.channels" = 2;
      "audio.position" = [
        "FL"
        "FR"
      ];
      "priority.session" = 1000;
      "object.linger" = true;
    }
    // args;
  };
in
lib.mkIf config.services.pipewire.enable {
  environment.etc."alsa/conf.d/60-rach2.conf".text = ''
    pcm_type.oss { lib "${plugins}/libasound_module_pcm_oss.so" }
    pcm.rach2 { type oss device /dev/dsp }
  '';
  services.pipewire.extraConfig.pipewire."60-rach2"."context.objects" = [
    (node {
      "factory.name" = "api.alsa.pcm.sink";
      "media.class" = "Audio/Sink";
      "node.name" = "rach2-output";
      "node.description" = "Speakers";
    })
    (node {
      "factory.name" = "api.alsa.pcm.source";
      "media.class" = "Audio/Source";
      "node.name" = "rach2-input";
      "node.description" = "Microphone";
    })
  ];
}
