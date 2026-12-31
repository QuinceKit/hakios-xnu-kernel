/*
 * libhakios-icons.dylib: the icons iOS draws are kept as they are, not compressed (etc/inject.conf names
 * iconservicesagent).
 *
 * iconservicesagent draws every application's icon in several sizes after each boot, and has CoreUI compress each
 * picture as ASTC, which is made for a processor that is not emulated: in QEMU on an x86-64 computer that took more of
 * its time than the drawing. CoreUI has a case for pictures that are not to be compressed, and who reads them asks no
 * more of them; they are larger, a few tens of megabytes in all.
 */
#include <objc/runtime.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>

static id (*compressed_data)(id, SEL, bool, int *, unsigned *);

static id
as_it_is(id self, SEL selector, bool compress, int *encoding, unsigned *rows)
{
	(void)compress;
	return compressed_data(self, selector, false, encoding, rows);
}

__attribute__((constructor)) static void
keep(void)
{
	Class wrapper = objc_getClass("CSIBitmapWrapper");
	Method method = wrapper ? class_getInstanceMethod(wrapper,
	    sel_registerName("compressedData:usedEncoding:andRowChunkSize:")) : NULL;
	const char *said = "hakios: icons: kept as they are, not compressed\n";

	if (method == NULL) {
		said = "hakios: icons: not the CoreUI this was written for; left alone\n";
	} else {
		compressed_data = (void *)method_getImplementation(method);
		method_setImplementation(method, (IMP)as_it_is);
	}
	write(STDERR_FILENO, said, strlen(said));
}
