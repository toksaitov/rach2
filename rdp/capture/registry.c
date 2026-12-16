/*
 * registry.c: the sources of frames and the H.264 encoders the RDP server
 * knows, by name.
 */

#include <string.h>

#include "capture.h"

#ifdef RDP_HAVE_PIPEWIRE
extern const struct rdp_capture_ops rdp_capture_pipewire;
#endif

#ifdef RDP_HAVE_WAYLAND
extern const struct rdp_capture_ops rdp_capture_wayland;
#endif

/* The sources, by name. */
static const struct rdp_capture_ops *const sources[] = {
    &rdp_capture_memory,
#ifdef RDP_HAVE_PIPEWIRE
    &rdp_capture_pipewire,
#endif
#ifdef RDP_HAVE_WAYLAND
    &rdp_capture_wayland,
#endif
    NULL,
};

#ifdef RDP_HAVE_ENCODERS
extern const struct rdp_encoder_ops rdp_encoder_va_egl;
extern const struct rdp_encoder_ops rdp_encoder_va_prime;
extern const struct rdp_encoder_ops rdp_encoder_va_upload;
extern const struct rdp_encoder_ops rdp_encoder_software;
#endif

/* The GPU's paths best first, as the HD 4400 measured them: EGL keeps 60
 * frames a second with the least of the processor, PRIME codes AVC420
 * alone, and upload converts on the processor. x264 takes any frame. */
const struct rdp_encoder_ops *const rdp_encoders[] = {
#ifdef RDP_HAVE_ENCODERS
    &rdp_encoder_va_egl,
    &rdp_encoder_va_prime,
    &rdp_encoder_va_upload,
    &rdp_encoder_software,
#endif
    NULL,
};

/** Look a source up by name, as capture.h says. */
const struct rdp_capture_ops *rdp_capture_find(const char *name)
{
    int i;

    for (i = 0; sources[i]; i++)
        if (strcmp(sources[i]->name, name) == 0)
            return sources[i];
    return NULL;
}

/** Look an encoder up by name, as capture.h says. */
const struct rdp_encoder_ops *rdp_encoder_find(const char *name)
{
    int i;

    for (i = 0; rdp_encoders[i]; i++)
        if (strcmp(rdp_encoders[i]->name, name) == 0)
            return rdp_encoders[i];
    return NULL;
}
