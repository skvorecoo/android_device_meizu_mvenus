package org.lineageos.mvenus.faceenroll;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.graphics.Outline;
import android.graphics.SurfaceTexture;
import android.hardware.biometrics.BiometricFaceConstants;
import android.hardware.biometrics.BiometricManager;
import android.hardware.face.FaceEnrollOptions;
import android.hardware.face.FaceManager;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.UserHandle;
import android.text.TextUtils;
import android.util.Log;
import android.view.Surface;
import android.view.TextureView;
import android.view.View;
import android.view.ViewOutlineProvider;
import android.widget.Button;
import android.widget.ProgressBar;
import android.widget.TextView;

import java.util.ArrayList;

/**
 * Minimal privileged face enrollment UI for Meizu mvenus.
 * The vendor Face HAL opens the front camera itself and requires a preview
 * Surface passed directly into FaceManager#enroll().
 */
public class FaceEnrollActivity extends Activity {
    private static final String TAG = "MvenusFaceEnroll";

    // Must match AOSP Settings BiometricEnrollBase / ChooseLockSettingsHelper constants.
    private static final String EXTRA_KEY_CHALLENGE_TOKEN = "hw_auth_token";
    private static final String EXTRA_KEY_REQUIRE_DIVERSITY = "accessibility_diversity";
    private static final String EXTRA_KEY_REQUIRE_VISION = "accessibility_vision";
    private static final String EXTRA_FINISHED_ENROLL_FACE = "finished_enrolling_face";

    private static final int RESULT_FINISHED = RESULT_FIRST_USER;
    private static final int RESULT_TIMEOUT = RESULT_FIRST_USER + 2;

    private FaceManager mFaceManager;
    private TextureView mTextureView;
    private TextView mSubtitleView;
    private ProgressBar mProgressBar;

    private byte[] mToken;
    private int mUserId;
    private int[] mDisabledFeatures;
    private FaceEnrollOptions mEnrollOptions;

    private CancellationSignal mCancel;
    private boolean mEnrolling;
    private boolean mEnrolled;
    private boolean mCanceling;
    private boolean mErrorShown;
    private int mTotalSteps = -1;

    private final TextureView.SurfaceTextureListener mSurfaceTextureListener =
            new TextureView.SurfaceTextureListener() {
                @Override
                public void onSurfaceTextureAvailable(
                        SurfaceTexture surfaceTexture, int width, int height) {
                    startEnrollWithSurface(surfaceTexture);
                }

                @Override
                public void onSurfaceTextureSizeChanged(
                        SurfaceTexture surfaceTexture, int width, int height) {}

                @Override
                public boolean onSurfaceTextureDestroyed(SurfaceTexture surfaceTexture) {
                    cancelEnrollment();
                    return true;
                }

                @Override
                public void onSurfaceTextureUpdated(SurfaceTexture surfaceTexture) {}
            };

    private final FaceManager.EnrollmentCallback mEnrollmentCallback =
            new FaceManager.EnrollmentCallback() {
                @Override
                public void onEnrollmentProgress(int remaining) {
                    if (mEnrolled || isFinishing()) {
                        return;
                    }
                    if (mTotalSteps < 0) {
                        mTotalSteps = Math.max(remaining + 1, 1);
                    }
                    final int done = Math.max(mTotalSteps - remaining, 0);
                    final int percent = Math.min((done * 100) / mTotalSteps, 100);
                    mProgressBar.setProgress(percent);

                    if (remaining == 0) {
                        mEnrolled = true;
                        mEnrolling = false;
                        mProgressBar.setProgress(100);
                        final Intent result = new Intent();
                        result.putExtra(EXTRA_FINISHED_ENROLL_FACE, true);
                        setResult(RESULT_FINISHED, result);
                        finish();
                    }
                }

                @Override
                public void onEnrollmentHelp(int helpMsgId, CharSequence helpString) {
                    if (!TextUtils.isEmpty(helpString) && !isFinishing()) {
                        mSubtitleView.setText(helpString);
                    }
                }

                @Override
                public void onEnrollmentError(int errMsgId, CharSequence errString) {
                    mEnrolling = false;
                    if (mEnrolled || isFinishing()) {
                        return;
                    }
                    if (mCanceling && errMsgId == BiometricFaceConstants.FACE_ERROR_CANCELED) {
                        return;
                    }
                    showErrorAndFinish(errMsgId, errString);
                }
            };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_face_enroll);

        mFaceManager = getSystemService(FaceManager.class);
        mTextureView = findViewById(R.id.texture_view);
        mSubtitleView = findViewById(R.id.subtitle);
        mProgressBar = findViewById(R.id.progress_bar);

        final Button cancelButton = findViewById(R.id.cancel_button);
        cancelButton.setOnClickListener(v -> {
            cancelEnrollment();
            setResult(RESULT_CANCELED);
            finish();
        });

        mTextureView.setOutlineProvider(new ViewOutlineProvider() {
            @Override
            public void getOutline(View view, Outline outline) {
                outline.setOval(0, 0, view.getWidth(), view.getHeight());
            }
        });
        mTextureView.setClipToOutline(true);

        final Intent intent = getIntent();
        mToken = intent.getByteArrayExtra(EXTRA_KEY_CHALLENGE_TOKEN);
        mUserId = intent.getIntExtra(Intent.EXTRA_USER_ID, UserHandle.myUserId());

        final ArrayList<Integer> disabled = new ArrayList<>();
        if (!intent.getBooleanExtra(EXTRA_KEY_REQUIRE_DIVERSITY, true)) {
            disabled.add(BiometricFaceConstants.FEATURE_REQUIRE_REQUIRE_DIVERSITY);
        }
        if (!intent.getBooleanExtra(EXTRA_KEY_REQUIRE_VISION, true)) {
            disabled.add(BiometricFaceConstants.FEATURE_REQUIRE_ATTENTION);
        }
        mDisabledFeatures = new int[disabled.size()];
        for (int i = 0; i < disabled.size(); i++) {
            mDisabledFeatures[i] = disabled.get(i);
        }

        final int reason = intent.getIntExtra(BiometricManager.EXTRA_ENROLL_REASON, -1);
        final FaceEnrollOptions.Builder optionsBuilder = new FaceEnrollOptions.Builder();
        optionsBuilder.setEnrollReason(
                reason != -1 ? reason : FaceEnrollOptions.ENROLL_REASON_UNKNOWN);
        mEnrollOptions = optionsBuilder.build();

        if (mFaceManager == null || mToken == null) {
            Log.e(TAG, "Missing FaceManager or hardwareAuthToken");
            showErrorAndFinish(BiometricFaceConstants.FACE_ERROR_UNABLE_TO_PROCESS, null);
            return;
        }

        mTextureView.setSurfaceTextureListener(mSurfaceTextureListener);
        if (mTextureView.isAvailable()) {
            startEnrollWithSurface(mTextureView.getSurfaceTexture());
        }
    }

    private void startEnrollWithSurface(SurfaceTexture texture) {
        if (mEnrolling || mEnrolled || mErrorShown || mFaceManager == null || mToken == null) {
            return;
        }
        mCanceling = false;
        mEnrolling = true;
        mCancel = new CancellationSignal();

        final Surface surface = new Surface(texture);
        try {
            mFaceManager.enroll(
                    mUserId,
                    mToken,
                    mCancel,
                    mEnrollmentCallback,
                    mDisabledFeatures,
                    surface,
                    false /* debugConsent */,
                    mEnrollOptions);
        } catch (RuntimeException e) {
            mEnrolling = false;
            Log.e(TAG, "FaceManager.enroll failed", e);
            showErrorAndFinish(BiometricFaceConstants.FACE_ERROR_UNABLE_TO_PROCESS, null);
        } finally {
            // The remote service holds its own handle; TextureView owns the SurfaceTexture.
            surface.release();
        }
    }

    private void cancelEnrollment() {
        if (mCancel != null && !mCancel.isCanceled()) {
            mCanceling = true;
            mCancel.cancel();
        }
        mEnrolling = false;
    }

    private void showErrorAndFinish(int errMsgId, CharSequence errString) {
        if (mErrorShown || isFinishing()) {
            return;
        }
        mErrorShown = true;

        final CharSequence message;
        if (!TextUtils.isEmpty(errString)) {
            message = errString;
        } else if (errMsgId == BiometricFaceConstants.FACE_ERROR_TIMEOUT) {
            message = getString(R.string.face_enroll_error_timeout);
        } else {
            message = getString(R.string.face_enroll_error_generic);
        }

        final int resultCode = errMsgId == BiometricFaceConstants.FACE_ERROR_TIMEOUT
                ? RESULT_TIMEOUT
                : RESULT_CANCELED;

        new AlertDialog.Builder(this)
                .setTitle(R.string.face_enroll_error_title)
                .setMessage(message)
                .setCancelable(false)
                .setPositiveButton(R.string.face_enroll_ok, (dialog, which) -> {
                    setResult(resultCode);
                    finish();
                })
                .show();
    }

    @Override
    protected void onPause() {
        cancelEnrollment();
        super.onPause();
    }

    @Override
    protected void onStop() {
        mTextureView.setSurfaceTextureListener(null);
        cancelEnrollment();
        if (!mEnrolled && !isChangingConfigurations() && !mErrorShown) {
            setResult(RESULT_TIMEOUT);
            finish();
        }
        super.onStop();
    }
}
