// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.ArrayList;

/**
 * Read-only content URIs (content://dev.darwindroid.app.files/PATH) for files in the shared storage that the guest asked to share
 * (TabletFiles.share): Quick Share and the share sheet's targets get them with a read grant, as from a FileProvider. Not exported:
 * only an app given a URI's grant can open it.
 */
public final class ShareProvider extends ContentProvider {
    static final String AUTHORITY = "dev.darwindroid.app.files";
    private static final String[] COLUMNS = {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE};

    /** The URI of a path relative to the shared storage ("Download/From Mac/a.pdf"). */
    static Uri uri(String relative) {
        Uri.Builder b = new Uri.Builder().scheme("content").authority(AUTHORITY);
        for (String part : relative.split("/")) if (!part.isEmpty()) b.appendPath(part);
        return b.build();
    }

    static String type(String path) {
        return TabletFiles.mimeOf(new File(path).getName());
    }

    /** The file a URI names, only inside the shared storage. */
    private static File file(Uri uri) throws FileNotFoundException {
        File root = TabletFiles.root();
        File f = root;
        for (String part : uri.getPathSegments()) {
            if (part.isEmpty() || part.equals(".") || part.equals("..") || part.indexOf('/') >= 0) throw new FileNotFoundException(uri.toString());
            f = new File(f, part);
        }
        try {
            String r = root.getCanonicalPath(), c = f.getCanonicalPath();
            if (!c.startsWith(r + "/")) throw new FileNotFoundException(uri + ": outside the shared storage");
        } catch (IOException e) {
            throw new FileNotFoundException(uri + ": " + e.getMessage());
        }
        if (!f.isFile()) throw new FileNotFoundException(uri.toString());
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
        String last = uri.getLastPathSegment();
        return last != null ? TabletFiles.mimeOf(last) : null;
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
