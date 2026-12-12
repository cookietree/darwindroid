// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.ArrayList;

/**
 * The picture the guest copied, as a content URI (content://dev.darwindroid.app.clip/clip-N.png): Android's clipboard holds pictures by
 * URI, not by bytes (ClipboardBridge). The file is in the app's cache, and only the latest is kept. Not exported: the clipboard
 * service gives the app that pastes a read grant for the URI, as with a FileProvider.
 */
public final class ClipboardProvider extends ContentProvider {
    static final String AUTHORITY = "dev.darwindroid.app.clip";
    private static final String[] COLUMNS = {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE};

    private static File directory(Context context) {
        return new File(context.getCacheDir(), "clip");
    }

    /** Stores the guest's picture in place of the one before it; the URI for the clipboard. */
    static synchronized Uri store(Context context, byte[] png) throws IOException {
        File dir = directory(context);
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("cannot create the clipboard's cache directory");
        File[] old = dir.listFiles();
        // (an app still pasting the old picture has it open; the file goes when it closes)
        if (old != null) for (File f : old) f.delete();
        String name = "clip-" + System.currentTimeMillis() + ".png";
        try (FileOutputStream out = new FileOutputStream(new File(dir, name))) {
            out.write(png);
        }
        return new Uri.Builder().scheme("content").authority(AUTHORITY).appendPath(name).build();
    }

    private File file(Uri uri) throws FileNotFoundException {
        String name = uri.getLastPathSegment();
        if (uri.getPathSegments().size() != 1 || name == null || !name.matches("clip-\\d+\\.png")) {
            throw new FileNotFoundException(uri.toString());
        }
        File f = new File(directory(getContext()), name);
        if (!f.isFile()) throw new FileNotFoundException(uri + ": replaced by a later copy");
        return f;
    }

    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder) {
        File f;
        try {
            f = file(uri);
        } catch (FileNotFoundException e) {
            return null;
        }
        ArrayList<String> columns = new ArrayList<>();
        ArrayList<Object> values = new ArrayList<>();
        for (String column : projection != null ? projection : COLUMNS) {   // only the columns this knows, as FileProvider
            if (OpenableColumns.DISPLAY_NAME.equals(column)) {
                columns.add(column);
                values.add(f.getName());
            } else if (OpenableColumns.SIZE.equals(column)) {
                columns.add(column);
                values.add(f.length());
            }
        }
        MatrixCursor cursor = new MatrixCursor(columns.toArray(new String[0]), 1);
        cursor.addRow(values.toArray());
        return cursor;
    }

    @Override
    public String getType(Uri uri) {
        return "image/png";
    }

    @Override
    public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        if (!"r".equals(mode)) throw new FileNotFoundException("read only: " + uri);
        return ParcelFileDescriptor.open(file(uri), ParcelFileDescriptor.MODE_READ_ONLY);
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        throw new UnsupportedOperationException("read only");
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException("read only");
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException("read only");
    }
}
