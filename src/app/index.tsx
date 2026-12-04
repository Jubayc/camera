import * as MediaLibrary from "expo-media-library/legacy";
import { useFocusEffect } from "expo-router";
import { SymbolView } from "expo-symbols";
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
    StatusBar,
    Text,
    TouchableOpacity,
    useWindowDimensions,
    View,
    type LayoutChangeEvent,
} from "react-native";
import { SafeAreaView, useSafeAreaInsets } from "react-native-safe-area-context";

const ACTIVE_COLOR = "#FFD60A";
const CAPTURE_MODES = ["JPEG", "RAW"] as const;
const DEFAULT_BURST_COUNT = 8;
const IS_ANDROID = Platform.OS === "android";
const SHUTTER_TOP = 12;
const SHUTTER_SIZE = 78;
const PREVIEW_BELOW_SHUTTER = 8;
const PREVIEW_OVERLAP = SHUTTER_TOP + SHUTTER_SIZE + PREVIEW_BELOW_SHUTTER;

function logLayout(name: string, { nativeEvent: { layout } }: LayoutChangeEvent) {
  console.log(`[UI][Layout] ${name}`, layout);
}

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
  const [captureMode, setCaptureMode] =
    useState<(typeof CAPTURE_MODES)[number]>("JPEG");
  const [previewHeight, setPreviewHeight] = useState(0);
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

  const { height: windowHeight } = useWindowDimensions();
  const { top, right, bottom, left } = useSafeAreaInsets();

  useEffect(() => {
    console.log("[UI][Layout] safeAreaInsets", { top, right, bottom, left });
  }, [top, right, bottom, left]);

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

  const cameraControlsDisabled =
    !cameraReady || isCapturingRaw || isTakingPhoto;
  const rawMode = captureMode === "RAW" && rawSupported;
  const activeMode = rawMode ? "RAW" : "JPEG";
  const shutterDisabled =
    !IS_ANDROID ||
    cameraControlsDisabled ||
    (rawMode && processingStatus === "processing");
  const dngOptionDisabled = isCapturingRaw || processingStatus === "processing";

  return (
    <SafeAreaView
      style={styles.container}
      onLayout={(event) => logLayout("SafeAreaView / mainContainer", event)}
    >
      <StatusBar hidden />
      {IS_ANDROID && (
        <View style={styles.topBar} onLayout={(event) => logLayout("topBar", event)}>
          <TouchableOpacity
            style={[styles.toolbarButton, dngOptionDisabled && styles.buttonDisabled]}
            disabled={dngOptionDisabled}
            accessibilityRole="switch"
            accessibilityState={{ checked: keepIndividualFiles, disabled: dngOptionDisabled }}
            accessibilityLabel="Garder les fichiers DNG individuels"
            onPress={() => setKeepIndividualFiles((keep) => !keep)}
          >
            <SymbolView
              name={{ android: "file_copy" }}
              tintColor={keepIndividualFiles ? ACTIVE_COLOR : "#fff"}
              size={22}
            />
          </TouchableOpacity>
          <View style={styles.toolbarButtons}>
            <TouchableOpacity
              style={[styles.toolbarButton, cameraControlsDisabled && styles.buttonDisabled]}
              disabled={cameraControlsDisabled}
              accessibilityRole="button"
              accessibilityLabel={
                cameraFacing === "back"
                  ? "Passer à la caméra avant"
                  : "Passer à la caméra arrière"
              }
              onPress={toggleFacing}
            >
              <SymbolView name={{ android: "flip_camera_android" }} tintColor="#fff" size={28} />
            </TouchableOpacity>
            <TouchableOpacity
              style={[styles.toolbarButton, cameraControlsDisabled && styles.buttonDisabled]}
              disabled={cameraControlsDisabled}
              accessibilityRole="button"
              accessibilityLabel={
                torchUnavailable
                  ? "Lampe indisponible"
                  : torchEnabled ? "Éteindre la lampe" : "Allumer la lampe"
              }
              onPress={toggleTorch}
            >
              <SymbolView
                name={{ android: torchUnavailable ? "flash_off" : "flash_on" }}
                tintColor={torchEnabled && !torchUnavailable ? ACTIVE_COLOR : "#fff"}
                size={28}
              />
            </TouchableOpacity>
          </View>
        </View>
      )}

      <View
        style={styles.previewArea}
        onLayout={(event) => {
          logLayout("previewArea", event);
          setPreviewHeight(event.nativeEvent.layout.height);
        }}
      >
        <View style={styles.cameraFrame} onLayout={(event) => logLayout("cameraFrame", event)}>
          {IS_ANDROID ? (
            <RawCameraPreview style={StyleSheet.absoluteFill} />
          ) : (
            <View style={[StyleSheet.absoluteFill, styles.unsupportedPreview]}>
              <Text style={styles.unsupportedPreviewText}>
                L&apos;aperçu et la capture natifs sont disponibles sur Android.
              </Text>
            </View>
          )}
          {IS_ANDROID && (
            <View pointerEvents="none" style={StyleSheet.absoluteFill}>
              <View style={[styles.verticalGridLine, { left: "33.333%" }]} />
              <View style={[styles.verticalGridLine, { left: "66.667%" }]} />
              <View style={[styles.horizontalGridLine, { top: "33.333%" }]} />
              <View style={[styles.horizontalGridLine, { top: "66.667%" }]} />
            </View>
          )}
          {IS_ANDROID && !cameraReady && !burstError ? (
            <View pointerEvents="none" style={styles.rawLoadingOverlay}>
              <ActivityIndicator size="large" color="#fff" />
              <Text style={styles.rawLoadingTitle}>Ouverture de Camera2…</Text>
            </View>
          ) : isCapturingRaw ? (
            <View pointerEvents="none" style={styles.rawLoadingOverlay}>
              <ActivityIndicator size="large" color="#fff" />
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
                <ActivityIndicator size="large" color="#fff" />
              )}
              <Text style={styles.rawLoadingTitle}>
                {processingStatus === "processing" ? "Traitement…" : "Enregistré"}
              </Text>
            </View>
          ) : null}
        </View>
      </View>

      <View style={styles.bottomBar} onLayout={(event) => logLayout("bottomBar", event)}>
        <TouchableOpacity
          style={[styles.captureButtonOuter, shutterDisabled && styles.buttonDisabled]}
          onLayout={(event) => logLayout("shutter (relative to bottomBar)", event)}
          activeOpacity={0.7}
          disabled={shutterDisabled}
          accessibilityRole="button"
          accessibilityLabel={rawMode ? "Prendre une rafale RAW" : "Prendre une photo JPEG"}
          onPress={rawMode ? takeRawBurst : takePicture}
        >
          <View style={styles.captureButtonInner} />
        </TouchableOpacity>
        <View style={styles.modeSelector}>
          {CAPTURE_MODES.map((mode) => {
            const selected = mode === activeMode;
            const disabled = mode === "RAW" && !rawSupported;
            return (
              <TouchableOpacity
                key={mode}
                style={styles.modeButton}
                disabled={disabled}
                accessibilityRole="radio"
                accessibilityState={{ checked: selected, disabled }}
                accessibilityLabel={disabled ? "RAW indisponible" : mode}
                onPress={() => setCaptureMode(mode)}
              >
                <Text style={[
                  styles.modeLabel,
                  selected && styles.activeModeLabel,
                  disabled && styles.buttonDisabled,
                ]}>
                  {mode}
                </Text>
              </TouchableOpacity>
            );
          })}
        </View>
        {burstError && (
          <Text style={styles.errorText} accessibilityLiveRegion="polite">
            {burstError}
          </Text>
        )}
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
    </SafeAreaView>
  );
}

const styles = StyleSheet.create({
  container: {
    flex: 1,
    backgroundColor: "#000",
  },
  topBar: {
    paddingTop: 16,
    paddingBottom: 8,
    paddingHorizontal: 20,
    flexDirection: "row",
    justifyContent: "space-between",
    alignItems: "center",
  },
  toolbarButtons: {
    flexDirection: "row",
    gap: 12,
  },
  toolbarButton: {
    width: 44,
    height: 44,
    alignItems: "center",
    justifyContent: "center",
  },
  previewArea: {
    flex: 1,
    marginHorizontal: 8,
    marginBottom: -PREVIEW_OVERLAP,
  },
  cameraFrame: {
    flex: 1,
    borderRadius: 12,
    overflow: "hidden",
    backgroundColor: "#000",
  },
  verticalGridLine: {
    position: "absolute",
    top: 0,
    bottom: 0,
    width: StyleSheet.hairlineWidth,
    backgroundColor: "rgba(255,255,255,0.30)",
  },
  horizontalGridLine: {
    position: "absolute",
    left: 0,
    right: 0,
    height: StyleSheet.hairlineWidth,
    backgroundColor: "rgba(255,255,255,0.30)",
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
  errorText: {
    color: "#ff6961",
    fontSize: 12,
    textAlign: "center",
  },
  bottomBar: {
    minHeight: 178,
    alignItems: "center",
    zIndex: 1,
    paddingTop: PREVIEW_OVERLAP,
    paddingHorizontal: 16,
    paddingBottom: 12,
  },
  fusionTimeText: {
    color: "#aaa",
    fontSize: 12,
    textAlign: "center",
  },
  captureButtonOuter: {
    position: "absolute",
    top: SHUTTER_TOP,
    alignSelf: "center",
    zIndex: 1,
    width: SHUTTER_SIZE,
    height: SHUTTER_SIZE,
    borderRadius: SHUTTER_SIZE / 2,
    borderWidth: 3,
    borderColor: "#555",
    justifyContent: "center",
    alignItems: "center",
  },
  captureButtonInner: {
    width: 66,
    height: 66,
    borderRadius: 33,
    backgroundColor: "#fff",
  },
  modeSelector: {
    flexDirection: "row",
    gap: 12,
  },
  modeButton: {
    minWidth: 60,
    minHeight: 44,
    alignItems: "center",
    justifyContent: "center",
  },
  modeLabel: {
    color: "#fff",
    fontSize: 13,
    fontWeight: "600",
    letterSpacing: 1,
  },
  activeModeLabel: {
    color: ACTIVE_COLOR,
  },
  buttonDisabled: {
    opacity: 0.4,
  },
  permissionContainer: {
    flex: 1,
    backgroundColor: "#000",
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
    backgroundColor: "#262626",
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
