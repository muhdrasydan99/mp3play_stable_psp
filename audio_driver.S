	.set noreorder

#include "pspimport.s"

IMPORT_START "sceAudio_driver",0x00010000
IMPORT_FUNC  "sceAudio_driver",0x38553111,sceAudioSRCChReserve
IMPORT_FUNC  "sceAudio_driver",0x5C37C0AE,sceAudioSRCChRelease
IMPORT_FUNC  "sceAudio_driver",0xE0727056,sceAudioSRCOutputBlocking
