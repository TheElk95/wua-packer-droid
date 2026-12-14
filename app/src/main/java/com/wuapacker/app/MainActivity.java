package com.wuapacker.app;

import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Process;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.Switch;
import android.widget.TextView;
import androidx.activity.result.ActivityResultLauncher;
import androidx.activity.result.contract.ActivityResultContracts;
import androidx.appcompat.app.AppCompatActivity;
import java.io.File;

public class MainActivity extends AppCompatActivity {
    static {
        System.loadLibrary("wuapacker");
    }

    public native String packFolderToWua(String inputDir, String outputFile);
    public native void cancelPacking();

    private EditText inputEdit;
    private EditText outputEdit;
    private ProgressBar progressBar;
    private TextView statusText;
    private TextView logText;
    private volatile boolean isPacking = false;
    private boolean pickingOutputFolder = false;
    private ActivityResultLauncher<Intent> folderPickerLauncher;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_main);

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && !Environment.isExternalStorageManager()) {
            Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
            intent.setData(Uri.parse("package:" + getPackageName()));
            startActivity(intent);
        }

        inputEdit = findViewById(R.id.inputPath);
        Button browseBtn = findViewById(R.id.browseButton);
        Switch altOutputSwitch = findViewById(R.id.altOutputSwitch);
        LinearLayout outputPathContainer = findViewById(R.id.outputPathContainer);
        outputEdit = findViewById(R.id.outputPath);
        Button browseOutputBtn = findViewById(R.id.browseOutputButton);
        Button packBtn = findViewById(R.id.packButton);
        Switch deleteOldSwitch = findViewById(R.id.deleteOldSwitch);
        progressBar = findViewById(R.id.progressBar);
        statusText = findViewById(R.id.statusText);
        logText = findViewById(R.id.logText);

        outputPathContainer.setVisibility(altOutputSwitch.isChecked() ? View.VISIBLE : View.GONE);
        altOutputSwitch.setOnCheckedChangeListener((buttonView, isChecked) -> {
            outputPathContainer.setVisibility(isChecked ? View.VISIBLE : View.GONE);
        });

        folderPickerLauncher = registerForActivityResult(
                new ActivityResultContracts.StartActivityForResult(),
                result -> {
                    if (result.getResultCode() == RESULT_OK && result.getData() != null) {
                        Uri treeUri = result.getData().getData();
                        if (treeUri != null) {
                            String resolvedPath = resolveTreeUriToPath(treeUri);
                            if (resolvedPath != null) {
                                if (pickingOutputFolder) {
                                    outputEdit.setText(resolvedPath);
                                } else {
                                    inputEdit.setText(resolvedPath);
                                }
                            } else {
                                statusText.setText("Could not resolve folder path. Please type it manually.");
                            }
                        }
                    }
                }
        );

        browseBtn.setOnClickListener(v -> {
            pickingOutputFolder = false;
            Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            folderPickerLauncher.launch(intent);
        });

        browseOutputBtn.setOnClickListener(v -> {
            pickingOutputFolder = true;
            Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            folderPickerLauncher.launch(intent);
        });

        packBtn.setOnClickListener(v -> {
            if (isPacking) {
                cancelPacking();
                packBtn.setEnabled(false);
                packBtn.setText("Stopping...");
                statusText.setText("Cancelling and cleaning up...");
                logText.setText("Stopping compression loop...");
                return;
            }

            String rawPath = inputEdit.getText().toString().trim();
            while (rawPath.endsWith("/") && rawPath.length() > 1) {
                rawPath = rawPath.substring(0, rawPath.length() - 1);
            }

            if (rawPath.isEmpty()) {
                statusText.setText("Please select or enter a folder path.");
                return;
            }

            final String inPath = rawPath;
            final String outPath;

            if (altOutputSwitch.isChecked()) {
                String rawOutDir = outputEdit.getText().toString().trim();
                while (rawOutDir.endsWith("/") && rawOutDir.length() > 1) {
                    rawOutDir = rawOutDir.substring(0, rawOutDir.length() - 1);
                }
                if (rawOutDir.isEmpty()) {
                    statusText.setText("Please select or enter an alternative output folder.");
                    return;
                }
                String folderName = new File(inPath).getName();
                if (folderName.isEmpty()) {
                    folderName = "archive";
                }
                outPath = rawOutDir + "/" + folderName + ".wua";
            } else {
                outPath = inPath + ".wua";
            }

            final boolean deleteOld = deleteOldSwitch.isChecked();

            isPacking = true;
            packBtn.setText("Cancel");
            browseBtn.setEnabled(false);
            altOutputSwitch.setEnabled(false);
            outputEdit.setEnabled(false);
            browseOutputBtn.setEnabled(false);
            deleteOldSwitch.setEnabled(false);
            inputEdit.setEnabled(false);
            progressBar.setVisibility(View.VISIBLE);
            progressBar.setProgress(0);
            statusText.setText("Scanning folder...");
            logText.setText("Starting scan...");
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

            new Thread(() -> {
                Process.setThreadPriority(Process.THREAD_PRIORITY_DEFAULT);
                String result = packFolderToWua(inPath, outPath);
                if (result.startsWith("Success") && deleteOld) {
                    updateLog("Deleting old source folder...");
                    boolean deleted = deleteRecursive(new File(inPath));
                    if (deleted) {
                        result += "\nOld folder deleted.";
                    } else {
                        result += "\nWarning: Could not fully delete the old folder.";
                    }
                }
                final String finalResult = result;
                runOnUiThread(() -> {
                    isPacking = false;
                    getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                    packBtn.setText("Pack into .WUA");
                    packBtn.setEnabled(true);
                    browseBtn.setEnabled(true);
                    altOutputSwitch.setEnabled(true);
                    outputEdit.setEnabled(true);
                    browseOutputBtn.setEnabled(true);
                    deleteOldSwitch.setEnabled(true);
                    inputEdit.setEnabled(true);
                    if (finalResult.startsWith("Success")) {
                        progressBar.setProgress(100);
                        logText.setText("Done.");
                    } else {
                        progressBar.setVisibility(View.GONE);
                        logText.setText("");
                    }
                    statusText.setText(finalResult);
                });
            }).start();
        });
    }

    public void updateProgress(int percent, String message) {
        runOnUiThread(() -> {
            if (isPacking) {
                progressBar.setProgress(percent);
                statusText.setText(message);
            }
        });
    }

    public void updateLog(String line) {
        runOnUiThread(() -> {
            if (isPacking) {
                logText.setText(line);
            }
        });
    }

    private String resolveTreeUriToPath(Uri treeUri) {
        try {
            String docId = DocumentsContract.getTreeDocumentId(treeUri);
            String[] split = docId.split(":", 2);
            String volume = split[0];
            String relPath = split.length > 1 ? split[1] : "";

            String basePath;
            if ("primary".equalsIgnoreCase(volume)) {
                basePath = Environment.getExternalStorageDirectory().getAbsolutePath();
            } else {
                basePath = "/storage/" + volume;
            }

            if (relPath.isEmpty()) {
                return basePath;
            }
            return basePath + "/" + relPath;
        } catch (Exception e) {
            return null;
        }
    }

    private boolean deleteRecursive(File fileOrDir) {
        if (fileOrDir.isDirectory()) {
            File[] children = fileOrDir.listFiles();
            if (children != null) {
                for (File child : children) {
                    deleteRecursive(child);
                }
            }
        }
        return fileOrDir.delete();
    }
}