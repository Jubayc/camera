import { requireNativeModule } from "expo-modules-core";

export interface RawBurstResult {
  status: "capture_completed";
  count: number;
}

export interface CameraSwitchResult {
  facing: "back" | "front";
  rawSupported: boolean;
}

export interface RawJpegResult {
  uri: string;
}

export type RawDemosaicMethod = "rcd";

export interface RawDevelopmentSettings {
  demosaic: RawDemosaicMethod;
  ev: number;
  contrast: number;
  saturation: number;
  sharpness: number;
  temperature: number;
  shadows: number;
}

export interface RawProcessingResult {
  count: number;
  fusionTimeMs: number;
  individualCount: number;
  individualFilesKept: boolean;
  fusedFileName: string;
  directory: string;
  jpegUri?: string;
  demosaic?: RawDemosaicMethod;
}

interface RawCameraModule {
  captureRawBurst(
    count: number,
    keepIndividualFiles: boolean,
    settings?: RawDevelopmentSettings,
  ): Promise<RawBurstResult>;
  captureRawJpeg(): Promise<RawJpegResult>;
  switchCamera(): Promise<CameraSwitchResult>;
  setTorch(enabled: boolean): Promise<boolean>;
  startRawCamera(): void;
  stopRawCamera(): void;
  addListener(
    eventName: "onRawProcessingComplete",
    listener: (result: RawProcessingResult) => void,
  ): { remove(): void };
  addListener(
    eventName: "onRawProcessingError",
    listener: (error: { message: string }) => void,
  ): { remove(): void };
  addListener(
    eventName: "onRawCameraState",
    listener: (state: {
      ready: boolean;
      facing: "back" | "front";
      rawSupported: boolean;
      error?: string;
    }) => void,
  ): { remove(): void };
}

const RawCameraNative = requireNativeModule<RawCameraModule>("RawCamera");

const DEFAULT_RAW_DEVELOPMENT_SETTINGS: RawDevelopmentSettings = {
  demosaic: "rcd",
  ev: 0,
  contrast: 1,
  saturation: 1.2,
  sharpness: 0.8,
  temperature: 0,
  shadows: 0.15,
};

export async function captureRawBurst(
  count: number = 8,
  keepIndividualFiles: boolean = false,
  settings: RawDevelopmentSettings = DEFAULT_RAW_DEVELOPMENT_SETTINGS,
): Promise<RawBurstResult> {
  if (!RawCameraNative?.captureRawBurst) {
    throw new Error(
      "Le module natif RawCamera n'est pas chargé. Lancez l'application via un development build (npx expo run:android).",
    );
  }
  return await RawCameraNative.captureRawBurst(
    count,
    keepIndividualFiles,
    settings,
  );
}

export async function captureRawJpeg(): Promise<RawJpegResult> {
  if (!RawCameraNative?.captureRawJpeg) {
    throw new Error(
      "Le module natif RawCamera ne peut pas capturer de JPEG dans cet environnement.",
    );
  }
  return await RawCameraNative.captureRawJpeg();
}

export async function switchRawCamera(): Promise<CameraSwitchResult> {
  if (!RawCameraNative?.switchCamera) {
    throw new Error(
      "Le basculement Camera2 est indisponible dans cet environnement.",
    );
  }
  return await RawCameraNative.switchCamera();
}

export async function setTorch(enabled: boolean): Promise<boolean> {
  if (!RawCameraNative?.setTorch) {
    throw new Error("Le contrôle de torche Camera2 est indisponible.");
  }
  return await RawCameraNative.setTorch(enabled);
}

export function startRawCamera(): void {
  RawCameraNative?.startRawCamera();
}

export function addRawProcessingListeners(
  onComplete: (result: RawProcessingResult) => void,
  onError: (error: { message: string }) => void,
  onCameraState?: (state: {
    ready: boolean;
    facing: "back" | "front";
    rawSupported: boolean;
    error?: string;
  }) => void,
) {
  if (!RawCameraNative) {
    throw new Error("Le module RawCamera natif est indisponible.");
  }

  const completeSubscription = RawCameraNative.addListener(
    "onRawProcessingComplete",
    onComplete,
  );
  const errorSubscription = RawCameraNative.addListener(
    "onRawProcessingError",
    onError,
  );
  const cameraStateSubscription = onCameraState
    ? RawCameraNative.addListener("onRawCameraState", onCameraState)
    : null;

  return {
    remove() {
      completeSubscription.remove();
      errorSubscription.remove();
      cameraStateSubscription?.remove();
    },
  };
}

export function stopRawCamera(): void {
  RawCameraNative?.stopRawCamera();
}

export default {
  captureRawBurst,
  captureRawJpeg,
  switchRawCamera,
  setTorch,
  startRawCamera,
  addRawProcessingListeners,
  stopRawCamera,
};

export { default as RawCameraPreview } from "./RawCameraPreview";
