import * as MediaLibrary from "expo-media-library/legacy";
import { useFocusEffect } from "expo-router";
import {
    addRawProcessingListeners,
    captureRawBurst,
    captureRawJpeg,
    RawCameraPreview,
    RawProcessingResult,
    setTorch,
    startRawCamera,
    stopRawCamera,
    switchRawCamera,
} from "raw-camera";
import { useCallback, useEffect, useRef, useState } from "react";
import {
    ActivityIndicator,
    Alert,
    Linking,
    PermissionsAndroid,
    Platform,
    StyleSheet,
    Switch,
    Text,
    TouchableOpacity,
    useWindowDimensions,
    View,
} from "react-native";

const DEFAULT_BURST_COUNT = 8;
const IS_ANDROID = Platform.OS === "android";

export default function Index() {
  const [cameraPermissionGranted, setCameraPermissionGranted] = useState<
    boolean | null
  >(IS_ANDROID ? null : true);
  const [
    cameraPermissionDeniedPermanently,
    setCameraPermissionDeniedPermanently,
  ] = useState(false);
  const [mediaPermission, requestMediaPermission] = MediaLibrary.usePermissions(
    {
      writeOnly: true,
    },
  );
  const [cameraFacing, setCameraFacing] = useState<"back" | "front">("back");
  const isTakingPhotoRef = useRef(false);
  const [isTakingPhoto, setIsTakingPhoto] = useState(false);
  const processingCompleteRef = useRef(false);
  const savedStatusTimeoutRef = useRef<ReturnType<typeof setTimeout> | null>(
    null,
  );

  const clearSavedStatusTimeout = useCallback(() => {
    if (savedStatusTimeoutRef.current) {
      clearTimeout(savedStatusTimeoutRef.current);
      savedStatusTimeoutRef.current = null;
    }
  }, []);

  // États pour la capture en rafale RAW
  const [isCapturingRaw, setIsCapturingRaw] = useState(false);
  const [keepIndividualFiles, setKeepIndividualFiles] = useState(false);
  const [fusionTimeMs, setFusionTimeMs] = useState<number | null>(null);
  const [cameraReady, setCameraReady] = useState(false);
  const [torchEnabled, setTorchEnabled] = useState(false);
  const [torchUnavailable, setTorchUnavailable] = useState(false);
  const [processingStatus, setProcessingStatus] = useState<
    "idle" | "processing" | "saved"
  >("idle");
  const [rawSavedResult, setRawSavedResult] =
    useState<RawProcessingResult | null>(null);
  const [rawSupported, setRawSupported] = useState(false);
  const rawDevelopmentSettings = {
    demosaic: "rcd" as const,
    ev: 0,
    contrast: 1,
    saturation: 1.2,
    sharpness: 0.8,
    temperature: 0,
    shadows: 0.15,
  };
  const [burstError, setBurstError] = useState<string | null>(null);

  const { width: windowWidth, height: windowHeight } = useWindowDimensions();

  useEffect(() => {
    if (Platform.OS !== "android") return;

    const listeners = addRawProcessingListeners(
      (result: RawProcessingResult) => {
        processingCompleteRef.current = true;
        setProcessingStatus("saved");
        setRawSavedResult(result);
        setFusionTimeMs(result.fusionTimeMs);
        console.log("[RawCamera] DNG enregistré:", result);
      },
      (error) => {
        processingCompleteRef.current = true;
        setProcessingStatus("idle");
        setRawSavedResult(null);
        setBurstError(error.message);
        console.error("[RawCamera] Erreur de traitement:", error.message);
      },
      (state) => {
        setCameraReady(state.ready);
        setCameraFacing(state.facing);
        setRawSupported(state.rawSupported);
        if (state.error) setBurstError(state.error);
        else if (state.ready) setBurstError(null);
      },
    );

    return () => {
      listeners.remove();
    };
  }, []);

  useFocusEffect(
    useCallback(() => {
      if (IS_ANDROID && cameraPermissionGranted) startRawCamera();
      return () => {
        clearSavedStatusTimeout();
        setProcessingStatus("idle");
        if (IS_ANDROID) stopRawCamera();
      };
    }, [cameraPermissionGranted, clearSavedStatusTimeout]),
  );

  useEffect(() => {
    if (processingStatus !== "saved") return;

    clearSavedStatusTimeout();
    savedStatusTimeoutRef.current = setTimeout(() => {
      setProcessingStatus("idle");
      savedStatusTimeoutRef.current = null;
    }, 2000);

    return clearSavedStatusTimeout;
  }, [processingStatus, clearSavedStatusTimeout]);

  const requestCameraPermission = useCallback(async () => {
    if (!IS_ANDROID) return false;
    try {
      const result = await PermissionsAndroid.request(
        PermissionsAndroid.PERMISSIONS.CAMERA,
      );
      const granted = result === PermissionsAndroid.RESULTS.GRANTED;
      setCameraPermissionGranted(granted);
      setCameraPermissionDeniedPermanently(
        result === PermissionsAndroid.RESULTS.NEVER_ASK_AGAIN,
      );
      return granted;
    } catch (error) {
      console.error("Erreur lors de la demande d'accès à la caméra :", error);
      setCameraPermissionGranted(false);
      return false;
    }
  }, []);

  useEffect(() => {
    if (!IS_ANDROID) return;
    let active = true;
    PermissionsAndroid.check(PermissionsAndroid.PERMISSIONS.CAMERA)
      .then((granted) => {
        if (!active) return;
        setCameraPermissionGranted(granted);
        if (!granted) void requestCameraPermission();
      })
      .catch((error) => {
        console.error("Impossible de vérifier l'accès à la caméra :", error);
        if (active) setCameraPermissionGranted(false);
      });
    return () => {
      active = false;
    };
  }, [requestCameraPermission]);

  // Demande de permission d'écriture dans la galerie
  useEffect(() => {
    if (
      mediaPermission &&
      !mediaPermission.granted &&
      mediaPermission.canAskAgain
    ) {
      requestMediaPermission();
    }
  }, [mediaPermission, requestMediaPermission]);

  // Calcul dynamique pour garder un ratio 3:4 en portrait et 4:3 en paysage sans déborder de l'écran
  const topBarHeight = Platform.OS === "ios" ? 90 : 70;
  const bottomBarHeight = 164;
  const availableHeight = Math.max(
    0,
    windowHeight - topBarHeight - bottomBarHeight,
  );
  const isPortrait = windowHeight >= windowWidth;

  let previewWidth = windowWidth;
  let previewHeight = (previewWidth * 4) / 3;

  if (isPortrait) {
    previewHeight = Math.min(
      availableHeight || windowHeight * 0.62,
      windowHeight * 0.72,
    );
    previewWidth = (previewHeight * 3) / 4;
    if (previewWidth > windowWidth) {
      previewWidth = windowWidth;
      previewHeight = (previewWidth * 4) / 3;
    }
  } else if (availableHeight > 0) {
    previewWidth = Math.min(windowWidth, (availableHeight * 4) / 3);
    previewHeight = (previewWidth * 3) / 4;
  }

  useEffect(() => {
    console.log("[UI][Boutons] État affichage:", {
      cameraPermissionLoaded: cameraPermissionGranted !== null,
      cameraPermissionGranted: cameraPermissionGranted ?? false,
      buttonsVisible: cameraPermissionGranted ?? false,
      buttonsDisabled:
        !cameraReady || isCapturingRaw || processingStatus === "processing",
      rawPreviewVisible: true,
      cameraReady,
      rawSupported,
      cameraFacing,
      processingStatus,
      keepIndividualFiles,
      fusionTimeMs,
      errorBannerVisible: burstError !== null,
      windowHeight,
      availableHeight,
      previewHeight,
    });
  }, [
    cameraPermissionGranted,
    rawSupported,
    cameraFacing,
    cameraReady,
    isCapturingRaw,
    processingStatus,
    keepIndividualFiles,
    fusionTimeMs,
    burstError,
    windowHeight,
    availableHeight,
    previewHeight,
  ]);

  if (IS_ANDROID && cameraPermissionGranted === null) {
    return <View style={styles.container} />;
  }

  if (IS_ANDROID && !cameraPermissionGranted) {
    const canRetry = !cameraPermissionDeniedPermanently;
    return (
      <View style={styles.permissionContainer}>
        <Text style={styles.permissionTitle}>Accès à la caméra requis</Text>
        <Text style={styles.permissionText}>
          {canRetry
            ? "Pour utiliser cette application, vous devez autoriser l'accès à la caméra."
            : "L'accès à la caméra est désactivé. Veuillez l'activer dans les paramètres de votre appareil pour continuer."}
        </Text>
        <TouchableOpacity
          style={styles.retryButton}
          onPress={() => {
            if (canRetry) {
              requestCameraPermission();
            } else {
              Linking.openSettings();
            }
          }}
        >
          <Text style={styles.retryButtonText}>
            {canRetry ? "Autoriser la caméra" : "Ouvrir les paramètres"}
          </Text>
        </TouchableOpacity>
      </View>
    );
  }

  const toggleFacing = async () => {
    if (!cameraReady || isCapturingRaw || isTakingPhoto) return;
    try {
      const result = await switchRawCamera();
      setCameraFacing(result.facing);
      setRawSupported(result.rawSupported);
      setCameraReady(false);
      setBurstError(null);
    } catch (error) {
      console.error("[RawCamera] Erreur lors du changement de caméra:", error);
      setBurstError(
        error instanceof Error
          ? error.message
          : "Impossible de changer de caméra.",
      );
    }
  };

  const toggleTorch = async () => {
    if (!cameraReady || isCapturingRaw || isTakingPhoto) return;
    try {
      const enabled = !torchEnabled;
      const ok = await setTorch(enabled);
      if (!ok) {
        setTorchUnavailable(true);
        setBurstError("Pas de flash");
        return;
      }
      setTorchUnavailable(false);
      setBurstError(null);
      setTorchEnabled(enabled);
    } catch (error) {
      console.error("[RawCamera] Erreur lors du commutateur de torche:", error);
      setTorchUnavailable(true);
      setBurstError(
        error instanceof Error
          ? error.message
          : "Impossible de contrôler la lampe.",
      );
    }
  };

  const ensureMediaPermission = async () => {
    if (mediaPermission?.granted) return true;

    try {
      const response = await requestMediaPermission();
      if (response?.granted) return true;
    } catch (err) {
      console.error("Erreur lors de la demande d'accès à la galerie :", err);
    }

    Alert.alert(
      "Permission refusée",
      "L'accès à la galerie est nécessaire pour enregistrer les photos.",
    );
    return false;
  };

  const takePicture = async () => {
    if (
      !IS_ANDROID ||
      isTakingPhotoRef.current ||
      isCapturingRaw ||
      !cameraReady
    )
      return;

    try {
      isTakingPhotoRef.current = true;
      setIsTakingPhoto(true);
      if (!(await ensureMediaPermission())) return;

      const result = await captureRawJpeg();
      console.log(
        "[RawCamera] Photo JPEG enregistrée dans MonApp:",
        result.uri,
      );
    } catch (err) {
      console.error("Erreur lors de la capture standard :", err);
    } finally {
      isTakingPhotoRef.current = false;
      setIsTakingPhoto(false);
    }
  };

  // 2. Capture de la rafale RAW via Camera2 (Module natif Kotlin)
  const takeRawBurst = async () => {
    console.log("[RawCamera] Demande de rafale:", {
      isCapturingRaw,
      isTakingPhoto: isTakingPhotoRef.current,
    });
    if (isCapturingRaw || isTakingPhotoRef.current || !cameraReady) {
      console.log("[RawCamera] Rafale ignorée: une capture est déjà en cours.");
      return;
    }

    if (!IS_ANDROID || !rawSupported) {
      return;
    }

    if (!(await ensureMediaPermission())) return;

    setBurstError(null);
    setFusionTimeMs(null);
    setProcessingStatus("idle");
    setRawSavedResult(null);
    processingCompleteRef.current = false;
    setIsCapturingRaw(true);
    console.log("[RawCamera] Début de la rafale.");

    try {
      console.log(
        `[RawCamera] Déclenchement rafale RAW (${DEFAULT_BURST_COUNT} images)...`,
      );
      const result = await captureRawBurst(
        DEFAULT_BURST_COUNT,
        keepIndividualFiles,
        rawDevelopmentSettings,
      );
      if (!processingCompleteRef.current) setProcessingStatus("processing");

      console.log("[RawCamera] Fin de la rafale avec succès:", {
        count: result.count,
        status: result.status,
      });
    } catch (err: any) {
      console.error("[RawCamera] Erreur pendant la rafale RAW:", err);
      setBurstError(err?.message || "Erreur inconnue lors de la rafale RAW");
    } finally {
      console.log(
        "[RawCamera] Finally rafale: remise à zéro et redémarrage de l’aperçu.",
      );
      setIsCapturingRaw(false);
    }
  };

  return (
    <View style={styles.container}>
      {/* Barre supérieure avec bouton de basculement de caméra */}
      <View style={[styles.topBar, { height: topBarHeight }]}>
        {IS_ANDROID && (
          <View style={styles.toolbarGroup}>
            <View style={styles.rawOptions}>
              <Text style={styles.rawOptionLabel}>
                Garder les DNG individuels
              </Text>
              <Switch
                value={keepIndividualFiles}
                onValueChange={setKeepIndividualFiles}
                disabled={isCapturingRaw || processingStatus === "processing"}
                accessibilityLabel="Garder les fichiers DNG individuels"
              />
            </View>
          </View>
        )}
        {IS_ANDROID && (
          <View style={styles.toolbarButtons}>
            <TouchableOpacity
              style={styles.torchButton}
              activeOpacity={0.7}
              disabled={!cameraReady || isCapturingRaw || isTakingPhoto}
              accessibilityLabel={
                torchEnabled ? "Éteindre la lampe" : "Allumer la lampe"
              }
              onPress={toggleTorch}
            >
              <Text style={styles.torchButtonText}>
                {torchUnavailable
                  ? "Lampe : N/A"
                  : `Lampe : ${torchEnabled ? "ON" : "OFF"}`}
              </Text>
            </TouchableOpacity>
            <TouchableOpacity
              style={styles.flipButton}
              activeOpacity={0.7}
              disabled={!cameraReady || isCapturingRaw || isTakingPhoto}
              accessibilityLabel={
                cameraFacing === "back"
                  ? "Passer à la caméra avant"
                  : "Passer à la caméra arrière"
              }
              onPress={toggleFacing}
            >
              <Text style={styles.flipButtonText}>
                {cameraFacing === "back" ? "🤳" : "🔄"}
              </Text>
            </TouchableOpacity>
          </View>
        )}
      </View>

      {/* Cadre de l'aperçu au format 3:4 */}
      <View
        style={[
          styles.cameraFrame,
          { width: previewWidth, height: previewHeight },
        ]}
      >
        {IS_ANDROID ? (
          <RawCameraPreview style={StyleSheet.absoluteFill} />
        ) : (
          <View style={[StyleSheet.absoluteFill, styles.unsupportedPreview]}>
            <Text style={styles.unsupportedPreviewText}>
              L&apos;aperçu et la capture natifs sont disponibles sur Android.
            </Text>
          </View>
        )}
        {IS_ANDROID && !cameraReady && !burstError ? (
          <View pointerEvents="none" style={styles.rawLoadingOverlay}>
            <ActivityIndicator size="large" color="#00D2FF" />
            <Text style={styles.rawLoadingTitle}>Ouverture de Camera2…</Text>
          </View>
        ) : isCapturingRaw ? (
          <View pointerEvents="none" style={styles.rawLoadingOverlay}>
            <ActivityIndicator size="large" color="#00D2FF" />
            <Text style={styles.rawLoadingTitle}>
              Rafale RAW Camera2 en cours
            </Text>
            <Text style={styles.rawLoadingSub}>
              Convergence 3A et capture des images...
            </Text>
          </View>
        ) : processingStatus === "processing" ||
          processingStatus === "saved" ? (
          <View pointerEvents="none" style={styles.rawLoadingOverlay}>
            {processingStatus === "processing" && (
              <ActivityIndicator size="large" color="#00D2FF" />
            )}
            <Text style={styles.rawLoadingTitle}>
              {processingStatus === "processing" ? "Traitement…" : "Enregistré"}
            </Text>
          </View>
        ) : null}
      </View>

      {burstError && (
        <View style={styles.errorBanner}>
          <Text style={styles.errorText}>⚠️ {burstError}</Text>
        </View>
      )}

      {/* Barre inférieure avec boutons de capture */}
      <View style={[styles.bottomBar, { height: bottomBarHeight }]}>
        <View style={styles.buttonsRow}>
          {/* Bouton photo standard JPEG */}
          <TouchableOpacity
            style={[
              styles.captureButtonOuter,
              (!IS_ANDROID ||
                !cameraReady ||
                isCapturingRaw ||
                isTakingPhoto) &&
                styles.buttonDisabled,
            ]}
            activeOpacity={0.7}
            disabled={
              !IS_ANDROID || !cameraReady || isCapturingRaw || isTakingPhoto
            }
            onPress={takePicture}
          >
            <View style={styles.captureButtonInner} />
          </TouchableOpacity>

          {/* Bouton rafale RAW Camera2 */}
          <TouchableOpacity
            style={[
              styles.rawButton,
              (!cameraReady ||
                !rawSupported ||
                isCapturingRaw ||
                processingStatus === "processing") &&
                styles.buttonDisabled,
              !rawSupported && styles.rawButtonUnsupported,
            ]}
            activeOpacity={0.8}
            disabled={
              !cameraReady ||
              !rawSupported ||
              isCapturingRaw ||
              processingStatus === "processing"
            }
            onPress={takeRawBurst}
          >
            <Text
              style={[
                styles.rawButtonIcon,
                !rawSupported && styles.rawButtonUnsupportedText,
              ]}
            >
              ⚡
            </Text>
            <Text
              style={[
                styles.rawButtonText,
                !rawSupported && styles.rawButtonUnsupportedText,
              ]}
            >
              Rafale RAW
            </Text>
            <Text
              style={[
                styles.rawButtonBadge,
                !rawSupported && styles.rawButtonUnsupportedText,
              ]}
            >
              ({DEFAULT_BURST_COUNT})
            </Text>
          </TouchableOpacity>
        </View>
        {fusionTimeMs !== null && (
          <Text style={styles.fusionTimeText}>
            Fusion RAW : {fusionTimeMs} ms
          </Text>
        )}
        {rawSavedResult && (
          <Text style={styles.fusionTimeText}>
            {rawSavedResult.individualCount + 1} fichier(s) dans{" "}
            {rawSavedResult.directory}
          </Text>
        )}
      </View>
    </View>
  );
}

const styles = StyleSheet.create({
  container: {
    flex: 1,
    backgroundColor: "#121212",
  },
  topBar: {
    width: "100%",
    paddingTop: Platform.OS === "ios" ? 44 : 20,
    paddingHorizontal: 20,
    flexDirection: "row",
    justifyContent: "space-between",
    alignItems: "center",
  },
  toolbarGroup: {
    flexDirection: "column",
    alignItems: "flex-start",
    gap: 8,
  },
  rawOptions: {
    flexDirection: "row",
    alignItems: "center",
    gap: 8,
  },
  rawOptionLabel: {
    color: "#ffffff",
    fontSize: 12,
  },
  demosaicSelector: {
    flexDirection: "row",
    alignItems: "center",
    gap: 6,
    flexWrap: "wrap",
  },
  demosaicChip: {
    backgroundColor: "rgba(255,255,255,0.08)",
    borderRadius: 999,
    paddingVertical: 5,
    paddingHorizontal: 10,
    borderWidth: 1,
    borderColor: "rgba(255,255,255,0.15)",
  },
  demosaicChipSelected: {
    backgroundColor: "rgba(0, 210, 255, 0.2)",
    borderColor: "#00D2FF",
  },
  demosaicChipText: {
    fontSize: 10,
    color: "#dfeaf7",
    fontWeight: "700",
    textTransform: "uppercase",
  },
  demosaicChipTextSelected: {
    color: "#ffffff",
  },
  toolbarButtons: {
    flexDirection: "row",
    alignItems: "center",
    gap: 10,
  },
  torchButton: {
    backgroundColor: "rgba(255, 255, 255, 0.18)",
    borderRadius: 999,
    paddingVertical: 8,
    paddingHorizontal: 14,
    borderWidth: 1,
    borderColor: "rgba(255,255,255,0.18)",
  },
  torchButtonText: {
    color: "#ffffff",
    fontSize: 12,
    fontWeight: "700",
  },
  flipButton: {
    backgroundColor: "rgba(255, 255, 255, 0.18)",
    width: 44,
    height: 44,
    borderRadius: 22,
    justifyContent: "center",
    alignItems: "center",
  },
  flipButtonText: {
    fontSize: 20,
  },
  cameraFrame: {
    overflow: "hidden",
    backgroundColor: "#000",
    borderRadius: 8,
  },
  unsupportedPreview: {
    backgroundColor: "#1b1b1b",
    justifyContent: "center",
    alignItems: "center",
    padding: 24,
  },
  unsupportedPreviewText: {
    color: "#aaaaaa",
    textAlign: "center",
    fontSize: 14,
  },
  rawLoadingOverlay: {
    ...StyleSheet.absoluteFill,
    backgroundColor: "rgba(0, 0, 0, 0.45)",
    justifyContent: "center",
    alignItems: "center",
    padding: 20,
    gap: 12,
  },
  rawLoadingTitle: {
    color: "#ffffff",
    fontSize: 16,
    fontWeight: "bold",
    textAlign: "center",
  },
  rawLoadingSub: {
    color: "#888888",
    fontSize: 13,
    textAlign: "center",
  },
  errorBanner: {
    backgroundColor: "rgba(255, 69, 58, 0.2)",
    borderColor: "#FF453A",
    borderWidth: 1,
    borderRadius: 8,
    marginHorizontal: 16,
    paddingVertical: 8,
    paddingHorizontal: 12,
    maxWidth: "92%",
  },
  errorText: {
    color: "#FF453A",
    fontSize: 12,
    fontWeight: "500",
  },
  bottomBar: {
    width: "100%",
    justifyContent: "center",
    alignItems: "center",
    gap: 8,
  },
  fusionTimeText: {
    color: "#00D2FF",
    fontSize: 12,
  },
  buttonsRow: {
    flexDirection: "row",
    alignItems: "center",
    justifyContent: "center",
    gap: 24,
  },
  captureButtonOuter: {
    width: 76,
    height: 76,
    borderRadius: 38,
    borderWidth: 4,
    borderColor: "#ffffff",
    justifyContent: "center",
    alignItems: "center",
  },
  captureButtonInner: {
    width: 58,
    height: 58,
    borderRadius: 29,
    backgroundColor: "#ffffff",
  },
  rawButton: {
    backgroundColor: "#1E293B",
    borderColor: "#00D2FF",
    borderWidth: 2,
    paddingVertical: 12,
    paddingHorizontal: 18,
    borderRadius: 24,
    flexDirection: "row",
    alignItems: "center",
    gap: 6,
    shadowColor: "#00D2FF",
    shadowOffset: { width: 0, height: 2 },
    shadowOpacity: 0.3,
    shadowRadius: 6,
    elevation: 4,
  },
  rawButtonUnsupported: {
    backgroundColor: "#303030",
    borderColor: "#666666",
    shadowOpacity: 0,
    elevation: 0,
  },
  rawButtonUnsupportedText: {
    color: "#888888",
  },
  rawButtonIcon: {
    fontSize: 18,
  },
  rawButtonText: {
    color: "#ffffff",
    fontSize: 14,
    fontWeight: "bold",
  },
  rawButtonBadge: {
    color: "#00D2FF",
    fontSize: 12,
    fontWeight: "bold",
  },
  buttonDisabled: {
    opacity: 0.4,
  },
  permissionContainer: {
    flex: 1,
    backgroundColor: "#121212",
    justifyContent: "center",
    alignItems: "center",
    padding: 30,
  },
  permissionTitle: {
    fontSize: 20,
    fontWeight: "bold",
    color: "#ffffff",
    marginBottom: 12,
    textAlign: "center",
  },
  permissionText: {
    fontSize: 15,
    color: "#aaaaaa",
    textAlign: "center",
    lineHeight: 22,
    marginBottom: 24,
  },
  retryButton: {
    backgroundColor: "#007AFF",
    paddingVertical: 14,
    paddingHorizontal: 28,
    borderRadius: 10,
  },
  retryButtonText: {
    color: "#ffffff",
    fontSize: 16,
    fontWeight: "600",
  },
});
