/* SPDX-FileCopyrightText: 2026 DarwinDroid contributors */
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* pbtool: reads and writes a named pasteboard for the host test of ddclipd (run-host-test.sh), which runs ddclipd -b NAME so that
 * the test never touches the clipboard of whoever runs it.
 *
 *   pbtool NAME set-text [concealed|transient]   text from stdin (UTF-8)
 *   pbtool NAME get-text                         to stdout
 *   pbtool NAME set-png FILE [text]              the file's bytes as public.png (and stdin as text)
 *   pbtool NAME set-tiff FILE                    the PNG file converted, as public.tiff only
 *   pbtool NAME set-file FILE                    as Finder copies a file: its URL, its name as text, a picture as its icon
 *   pbtool NAME get TYPE FILE                    the data of a type (public.png, public.tiff) into FILE
 *   pbtool NAME types | count | release
 */
#import <AppKit/AppKit.h>

static NSData *input(void) {
    return [NSFileHandle.fileHandleWithStandardInput readDataToEndOfFile];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) {
            fprintf(stderr, "usage: pbtool NAME COMMAND [ARGUMENT...]\n");
            return 2;
        }
        NSPasteboard *board = [NSPasteboard pasteboardWithName:@(argv[1])];
        NSString *command = @(argv[2]);
        NSString *a = argc > 3 ? @(argv[3]) : nil, *b = argc > 4 ? @(argv[4]) : nil;
        if ([command isEqual:@"set-text"]) {
            NSString *text = [[NSString alloc] initWithData:input() encoding:NSUTF8StringEncoding];
            [board clearContents];
            if (![board setString:text forType:NSPasteboardTypeString]) return 1;
            if ([a isEqual:@"concealed"]) [board setString:@"" forType:@"org.nspasteboard.ConcealedType"];
            if ([a isEqual:@"transient"]) [board setString:@"" forType:@"org.nspasteboard.TransientType"];
        } else if ([command isEqual:@"get-text"]) {
            NSString *text = [board stringForType:NSPasteboardTypeString];
            if (!text) return 1;
            [NSFileHandle.fileHandleWithStandardOutput writeData:[text dataUsingEncoding:NSUTF8StringEncoding]];
        } else if ([command isEqual:@"set-png"] && a) {
            NSData *png = [NSData dataWithContentsOfFile:a];
            if (!png) return 1;
            [board clearContents];
            if (b) [board setString:[[NSString alloc] initWithData:input() encoding:NSUTF8StringEncoding] forType:NSPasteboardTypeString];
            if (![board setData:png forType:NSPasteboardTypePNG]) return 1;
        } else if ([command isEqual:@"set-tiff"] && a) {
            NSData *tiff = [NSBitmapImageRep imageRepWithData:[NSData dataWithContentsOfFile:a]].TIFFRepresentation;
            if (!tiff) return 1;
            [board clearContents];
            if (![board setData:tiff forType:NSPasteboardTypeTIFF]) return 1;
        } else if ([command isEqual:@"set-file"] && a) {
            NSData *tiff = [NSBitmapImageRep imageRepWithData:[NSData dataWithContentsOfFile:a]].TIFFRepresentation;
            if (!tiff) return 1;
            [board clearContents];
            [board setString:[NSURL fileURLWithPath:a].absoluteString forType:NSPasteboardTypeFileURL];
            [board setString:a.lastPathComponent forType:NSPasteboardTypeString];
            [board setData:tiff forType:NSPasteboardTypeTIFF];
        } else if ([command isEqual:@"get"] && a && b) {
            NSData *data = [board dataForType:a];
            if (!data || ![data writeToFile:b atomically:NO]) return 1;
        } else if ([command isEqual:@"types"]) {
            printf("%s\n", [board.types componentsJoinedByString:@" "].UTF8String ?: "");
        } else if ([command isEqual:@"count"]) {
            printf("%ld\n", (long)board.changeCount);
        } else if ([command isEqual:@"release"]) {
            [board releaseGlobally];
        } else {
            fprintf(stderr, "pbtool: unknown command\n");
            return 2;
        }
    }
    return 0;
}
