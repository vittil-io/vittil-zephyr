/*
 * The GNU build id the linker writes (--build-id=sha1, set by this module's
 * CMakeLists.txt), kept in the image so the device can report which build it
 * runs. The server matches it against the note in the uploaded ELF.
 */
SECTION_PROLOGUE(.note.gnu.build-id,,)
{
	__vittil_build_id_note = .;
	KEEP(*(.note.gnu.build-id))
} GROUP_ROM_LINK_IN(RAMABLE_REGION, ROMABLE_REGION)
