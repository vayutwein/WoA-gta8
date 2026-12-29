# gta8.sh.inc — platform hooks for Samsung Galaxy Tab A8 10.5 (SM-X200)

function platform_build_bootimg(){
	"${ROOTDIR}/tools/pack-bootimg-gta8.sh" \
		"${WORKSPACE}/uefi-${DEVICE}-kernel" \
		"${ROOTDIR}/Platform/${VENDOR_NAME}/${SOC_PLATFORM_L}/FdtBlob_compat/${PLATFORM_NAME}.dtb" \
		"${OUTDIR}/boot-${DEVICE}${EXT}.img" \
		||return "$?"
}
