package dev.aether.editor;

import android.app.Activity;
import android.os.Build;
import android.util.Log;
import android.view.Display;
import android.view.Window;
import android.view.WindowManager;

/**
 * Pede ao sistema o modo de tela com a maior taxa de atualização até o alvo
 * do app (120 Hz por padrão, ou {@code aether.target_fps}).
 *
 * <p>Medição de 23/10/2026 no POCO F7 (HyperOS): o nativo pedia 120 Hz com
 * {@code ANativeWindow_setFrameRate} e recebia sucesso, mas o VSYNC ficava em
 * 60,06 Hz e o SurfaceFlinger mostrava quadros a 16,65 ms. O setFrameRate é
 * um voto que a política do fabricante pode ignorar; {@code preferredDisplayModeId}
 * nos atributos da janela é o pedido explícito de modo, o mesmo que engines de
 * jogo usam para sair de 60 Hz. Os dois caminhos continuam ativos.
 */
final class DisplayRefresh {
    private static final String TAG = "Aether.Android";

    private DisplayRefresh() {}

    static void requestHighestRefreshRate(Activity activity, float targetHz) {
        try {
            Window window = activity.getWindow();
            Display display = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R
                    ? activity.getDisplay() : activity.getWindowManager().getDefaultDisplay();
            if (window == null || display == null) return;
            Display.Mode current = display.getMode();
            float limit = targetHz > 0f ? targetHz + 0.5f : 120.5f;
            Display.Mode best = current;
            for (Display.Mode mode : display.getSupportedModes()) {
                // Mesma resolução física: trocar só a taxa, nunca a resolução do painel.
                if (mode.getPhysicalWidth() != current.getPhysicalWidth()
                        || mode.getPhysicalHeight() != current.getPhysicalHeight()) continue;
                if (mode.getRefreshRate() > limit) continue;
                if (best.getRefreshRate() > limit || mode.getRefreshRate() > best.getRefreshRate() + 0.5f) {
                    best = mode;
                }
            }
            WindowManager.LayoutParams attributes = window.getAttributes();
            attributes.preferredDisplayModeId = best.getModeId();
            attributes.preferredRefreshRate = best.getRefreshRate();
            window.setAttributes(attributes);
            Log.i(TAG, String.format(java.util.Locale.ROOT,
                    "[FramePolicy] modo da janela=%d %.2f Hz (atual %.2f Hz, alvo %.0f Hz).",
                    best.getModeId(), best.getRefreshRate(), current.getRefreshRate(), targetHz));
        } catch (RuntimeException failure) {
            Log.w(TAG, "[FramePolicy] preferredDisplayModeId recusado", failure);
        }
    }

    static float targetFromIntent(Activity activity) {
        android.content.Intent intent = activity.getIntent();
        if (intent == null) return 120f;
        Object value = intent.getExtras() != null ? intent.getExtras().get("aether.target_fps") : null;
        if (value instanceof Number) return ((Number) value).floatValue();
        if (value instanceof String) {
            try { return Float.parseFloat((String) value); } catch (NumberFormatException ignored) { }
        }
        return 120f;
    }
}
