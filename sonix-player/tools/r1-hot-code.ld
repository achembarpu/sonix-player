/* Keep the playback and rendering code together for the R1 lock trial. */
SECTIONS
{
	.sonix_hot_text ALIGN(4096) :
	{
		__sonix_hot_start = .;
		build_target/system/audio/*.o(.text .text.* .gnu.linkonce.t.*)
		build_target/system/decode/*.o(.text .text.* .gnu.linkonce.t.*)
		build_target/lvgl/src/draw/sw/*.o(.text .text.* .gnu.linkonce.t.*)
		build_target/lvgl/src/draw/sw/blend/*.o(.text .text.* .gnu.linkonce.t.*)
		build_target/lvgl/src/misc/lv_color*.o(.text .text.* .gnu.linkonce.t.*)
		*/audio-target/lib/*.a:*(.text .text.* .gnu.linkonce.t.*)
		. = ALIGN(4096);
		__sonix_hot_end = .;
	}
}
INSERT BEFORE .text;
