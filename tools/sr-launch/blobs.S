/* Embedded files for the single-payload launcher (ps5-spotify-radio.elf).
 *
 * Paths are relative to the repository root; tools/sr-launch/build-ps5.sh
 * runs from there and passes -DSR_HAS_CA=1 only when
 * third_party/ca-bundle/cacert.pem exists (otherwise an empty blob).
 */
	.section .rodata
	.balign 8
	.globl sr_blob_radio_start
	.globl sr_blob_radio_end
sr_blob_radio_start:
	.incbin "dist/spotify-radio.elf"
sr_blob_radio_end:

	.balign 8
	.globl sr_blob_slx_start
	.globl sr_blob_slx_end
sr_blob_slx_start:
	.incbin "dist/soloist-ps5/slx.elf"
sr_blob_slx_end:

	.balign 8
	.globl sr_blob_config_start
	.globl sr_blob_config_end
sr_blob_config_start:
	.incbin "examples/spotify-radio.config.txt"
sr_blob_config_end:

	.balign 8
	.globl sr_blob_slxconf_start
	.globl sr_blob_slxconf_end
sr_blob_slxconf_start:
	.incbin "examples/slx.conf"
sr_blob_slxconf_end:

	.balign 8
	.globl sr_blob_ca_start
	.globl sr_blob_ca_end
sr_blob_ca_start:
#ifdef SR_HAS_CA
	.incbin "third_party/ca-bundle/cacert.pem"
#endif
sr_blob_ca_end:
