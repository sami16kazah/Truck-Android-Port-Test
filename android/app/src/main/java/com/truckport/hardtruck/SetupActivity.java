package com.truckport.hardtruck;

import android.app.Activity;
import android.content.Intent;
import android.database.Cursor;
import android.graphics.Color;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.view.Gravity;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;

/**
 * First-start screen: the game files are not part of the APK. The user picks
 * their own "18 Wheels of Steel Hard Truck" install folder and it is copied
 * into the app's storage (Android/data/com.truckport.hardtruck/files).
 */
public class SetupActivity extends Activity {
    private static final int PICK_FOLDER = 1;
    private TextView status;
    private Button pick;
    private File target;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        target = getExternalFilesDir(null);
        if (hasGame(target)) {
            startGame();
            return;
        }
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER);
        root.setPadding(48, 48, 48, 48);
        root.setBackgroundColor(Color.rgb(20, 20, 24));

        TextView title = new TextView(this);
        title.setText("Hard Truck 18 Wheels of Steel");
        title.setTextSize(24);
        title.setTextColor(Color.WHITE);
        title.setGravity(Gravity.CENTER);
        root.addView(title);

        status = new TextView(this);
        status.setText("The game files are not included in this app.\n\n"
                + "Copy your own \"18 Wheels of Steel Hard Truck\" folder (v1.2) to the phone, then choose it below. "
                + "It will be copied into the app (about 120 MB).\n\n"
                + "Alternatively copy the folder contents over USB to:\n" + target.getAbsolutePath());
        status.setTextSize(15);
        status.setTextColor(Color.LTGRAY);
        status.setGravity(Gravity.CENTER);
        status.setPadding(0, 32, 0, 32);
        root.addView(status);

        pick = new Button(this);
        pick.setText("Choose game folder");
        pick.setOnClickListener(v -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            startActivityForResult(i, PICK_FOLDER);
        });
        root.addView(pick);
        setContentView(root);
    }

    private static boolean hasGame(File dir) {
        return dir != null && new File(dir, "prism3d.exe").isFile() && new File(dir, "game").isDirectory();
    }

    private void startGame() {
        startActivity(new Intent(this, GameActivity.class));
        finish();
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req != PICK_FOLDER || res != RESULT_OK || data == null || data.getData() == null) return;
        final Uri tree = data.getData();
        pick.setEnabled(false);
        status.setText("Copying game files...");
        new Thread(() -> {
            String err = null;
            try {
                String rootId = DocumentsContract.getTreeDocumentId(tree);
                copyTree(tree, rootId, target, new long[1]);
            } catch (Exception e) {
                err = e.toString();
            }
            final String error = err;
            runOnUiThread(() -> {
                if (error == null && hasGame(target)) {
                    startGame();
                } else {
                    pick.setEnabled(true);
                    status.setText(error != null ? "Copy failed: " + error
                            : "That folder does not contain prism3d.exe and the game/ folder. "
                              + "Please choose the game's install folder.");
                }
            });
        }).start();
    }

    private void copyTree(Uri tree, String docId, File dest, long[] copied) throws Exception {
        if (!dest.isDirectory() && !dest.mkdirs()) throw new Exception("cannot create " + dest);
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, docId);
        String[] cols = {DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                DocumentsContract.Document.COLUMN_MIME_TYPE};
        try (Cursor c = getContentResolver().query(children, cols, null, null, null)) {
            if (c == null) return;
            while (c.moveToNext()) {
                String id = c.getString(0), name = c.getString(1), mime = c.getString(2);
                File out = new File(dest, name);
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) {
                    copyTree(tree, id, out, copied);
                    continue;
                }
                Uri doc = DocumentsContract.buildDocumentUriUsingTree(tree, id);
                try (InputStream in = getContentResolver().openInputStream(doc);
                     OutputStream os = new FileOutputStream(out)) {
                    byte[] buf = new byte[1 << 16];
                    int n;
                    while ((n = in.read(buf)) > 0) {
                        os.write(buf, 0, n);
                        copied[0] += n;
                    }
                }
                final long mb = copied[0] >> 20;
                final String cur = name;
                runOnUiThread(() -> status.setText("Copying game files... " + mb + " MB\n" + cur));
            }
        }
    }
}
