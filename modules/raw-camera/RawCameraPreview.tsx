import { requireNativeViewManager } from 'expo-modules-core';
import { Platform, View, type ViewProps } from 'react-native';
import type { ComponentType } from 'react';

const NativeRawCameraPreview: ComponentType<ViewProps> = (() => {
  if (Platform.OS !== 'android') return View;
  try {
    return requireNativeViewManager<ViewProps>('RawCamera', 'RawCameraPreview');
  } catch {
    return View;
  }
})();

export default function RawCameraPreview(props: ViewProps) {
  return <NativeRawCameraPreview {...props} />;
}
