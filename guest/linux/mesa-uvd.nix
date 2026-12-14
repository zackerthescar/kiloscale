# Opt-in Mesa fixes needed for r600 UVD (VA-API) decode in the guest (Mesa 26.3):
#  1. vlVaEndPicture only references surf->codec when decoder->destroy_fence exists; the r600/radeon UVD
#     decoder has none, so vaSyncSurface() fails with VA_STATUS_ERROR_INVALID_CONTEXT after every decode.
#  2. r600_pipe_shader_create() runs nir_deserialize() outside a glsl_type singleton reference, which
#     crashes (NULL linear ctx) in processes that never create a GL context (libva/ffmpeg).
# Enable with `kilo.uvdMesa = true;` (rebuilds Mesa).  The tests use an r600-only build instead:
#   nix build --impure --expr "$(cat .build/mesa-uvd.nix)" -o .build/mesa-uvd
{ config, lib, pkgs, ... }:
{
  options.kilo.uvdMesa = lib.mkEnableOption "Mesa patched for r600 UVD VA-API decode";
  config = lib.mkIf config.kilo.uvdMesa {
    hardware.graphics.package = pkgs.mesa.overrideAttrs (o: {
      postPatch = (o.postPatch or "") + ''
        sed -i 's/if (context->decoder->destroy_fence)/if (1)/' src/gallium/frontends/va/picture.c
        sed -i 's/sel->nir = nir_deserialize(NULL, nir_options, &blob_reader);/glsl_type_singleton_init_or_ref(); sel->nir = nir_deserialize(NULL, nir_options, \\&blob_reader);/' src/gallium/drivers/r600/r600_shader.c
      '';
    });
  };
}
