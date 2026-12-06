package expo.modules.rawcamera

import android.annotation.SuppressLint
import android.content.Context
import android.content.ContentValues
import android.graphics.Bitmap
import android.graphics.ImageFormat
import android.graphics.SurfaceTexture
import android.hardware.camera2.*
import android.hardware.camera2.params.BlackLevelPattern
import android.hardware.camera2.params.ColorSpaceTransform
import android.hardware.camera2.params.RggbChannelVector
import android.media.ExifInterface
import android.media.Image
import android.media.ImageReader
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import android.provider.MediaStore
import android.util.Log
import android.util.Size
import android.view.Surface
import expo.modules.kotlin.Promise
import expo.modules.kotlin.modules.Module
import expo.modules.kotlin.modules.ModuleDefinition
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.OutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

private const val TAG = "RawCameraModule"
private const val QUALITY_TAG = "RAW_QUALITY"

private data class RawCaptureFrame(
  val image: Image,
  val result: TotalCaptureResult,
  val pixels: ByteBuffer,
  val rowStride: Int,
  val pixelStride: Int
)

private data class RawExposureTiming(
  val previewExposureMs: Double,
  val exposureFactor: Double,
  val exposureTimeNs: Long,
  val sensitivityIso: Int,
  val previewResult: TotalCaptureResult
)

class RawCameraModule : Module() {
  private val cameraResourceLock = Any()
  private val processingExecutor = Executors.newSingleThreadExecutor()
  private val isProcessing = AtomicBoolean(false)
  @Volatile private var cameraThread: HandlerThread? = null
  @Volatile private var cameraHandler: Handler? = null
  @Volatile private var persistentCameraDevice: CameraDevice? = null
  @Volatile private var persistentCameraId: String? = null
  @Volatile private var persistentCaptureSession: CameraCaptureSession? = null
  @Volatile private var persistentRawReader: ImageReader? = null
  @Volatile private var persistentJpegReader: ImageReader? = null
  @Volatile private var previewView: RawCameraPreviewView? = null
  @Volatile private var previewSurface: Surface? = null
  @Volatile private var cameraOpening = false
  @Volatile private var sensorOrientation = 0
  @Volatile private var selectedLensFacing = CameraCharacteristics.LENS_FACING_BACK
  @Volatile private var selectedCameraId: String? = null
  @Volatile private var reopenAfterCameraClose = false
  @Volatile private var pendingJpegPromise: Promise? = null
  @Volatile private var pendingJpegTimeout: Runnable? = null
  @Volatile private var appInBackground = false
  @Volatile private var screenActive = false
  @Volatile private var activeCaptureCancel: (() -> Unit)? = null
  @Volatile private var releaseRequested = false
  @Volatile private var torchEnabled = false
  @Volatile private var torchAvailable = false

  private external fun nativeFuseRawFrames(
    inputBuffers: Array<ByteBuffer>,
    outputBuffer: ByteBuffer,
    width: Int,
    height: Int,
    rowStride: Int,
    pixelStride: Int,
    qualityBurst: Long,
    qualityCfa: Int,
    qualityBlack: Float,
    qualityWhite: Float,
    noiseProfiles: Array<DoubleArray?>
  ): Int

  private external fun nativeDevelopRaw(
    rawBuffer: ByteBuffer?,
    width: Int,
    height: Int,
    cfaPattern: String,
    blackLevel: Float,
    whiteLevel: Float,
    gainR: Float,
    gainGe: Float,
    gainGo: Float,
    gainB: Float,
    colorMatrix: FloatArray,
    sharedToneParameters: FloatArray?,
    reuseToneParameters: Boolean,
    burstBuffers: Array<ByteBuffer>?,
    rowStride: Int,
    pixelStride: Int,
    referenceIndex: Int,
    noiseProfile: DoubleArray?,
    qualityBurst: Long,
    singleRaw: Boolean
  ): ByteArray?

  companion object {
    init {
      System.loadLibrary("rawfusion")
    }
  }

  override fun definition() = ModuleDefinition {
    Name("RawCamera")
    Events("onRawProcessingComplete", "onRawProcessingError", "onRawCameraState")

    OnCreate {
      ensureCameraThread()
    }

    OnDestroy {
      releaseRequested = true
      activeCaptureCancel?.invoke()
      releaseCameraResources(closeReaders = true, stopThread = true)
      processingExecutor.shutdown()
    }

    View(RawCameraPreviewView::class) {
      Name("RawCameraPreview")

      OnViewDidUpdateProps { view ->
        previewView = view
        view.onPreviewSurfaceChanged = { surface ->
          previewSurface = surface
          if (surface == null) {
            activeCaptureCancel?.invoke()
            releaseCameraResources(closeReaders = false, stopThread = false)
          } else if (!appInBackground) {
            initializeCameraPreview()
          }
        }
      }

      OnViewDestroys { view ->
        if (previewView === view) {
          previewView = null
          previewSurface = null
          screenActive = false
          view.onPreviewSurfaceChanged = null
          view.releasePreviewSurface()
          releaseRequested = true
          activeCaptureCancel?.invoke()
          releaseCameraResources(closeReaders = true, stopThread = true)
        }
      }
    }

    OnActivityEntersBackground {
      appInBackground = true
      activeCaptureCancel?.invoke()
      releaseCameraResources(closeReaders = false, stopThread = false)
    }

    OnActivityEntersForeground {
      appInBackground = false
      releaseRequested = false
      initializeCameraPreview()
    }

    AsyncFunction("stopRawCamera") {
      screenActive = false
      releaseRequested = true
      activeCaptureCancel?.invoke()
      releaseCameraResources(closeReaders = true, stopThread = true)
    }

    AsyncFunction("startRawCamera") {
      screenActive = true
      releaseRequested = false
      initializeCameraPreview()
    }

    AsyncFunction("setTorch") { enabled: Boolean ->
      val context = appContext.reactContext
      val cameraManager = context?.getSystemService(Context.CAMERA_SERVICE) as? CameraManager
      val cameraId = selectedCameraId ?: cameraManager?.let { findCameraId(it, selectedLensFacing) }
      val characteristics = cameraId?.let { cameraManager?.getCameraCharacteristics(it) }
      val available = characteristics?.get(CameraCharacteristics.FLASH_INFO_AVAILABLE) == true
      torchAvailable = available

      if (!available) {
        torchEnabled = false
        Log.d("RAW_TIMING", "TORCH enabled=${torchEnabled} available=${available}")
        return@AsyncFunction false
      }

      torchEnabled = enabled
      Log.d("RAW_TIMING", "TORCH enabled=${torchEnabled} available=${available}")
      initializeCameraPreview()
      true
    }

    AsyncFunction("switchCamera") { promise: Promise ->
      switchCamera(promise)
    }

    AsyncFunction("captureRawJpeg") { promise: Promise ->
      val handler = cameraHandler
      if (handler == null || !handler.post { captureJpeg(promise) }) {
        promise.reject("CAMERA_NOT_READY", "L'aperçu Camera2 n'est pas encore prêt", null)
      }
    }

    AsyncFunction("captureRawBurst") { burstCountArg: Int?, keepIndividualFilesArg: Boolean?, settingsArg: Map<String, Any?>?, promise: Promise ->
      val burstCount = burstCountArg ?: 8
      val keepIndividualFiles = keepIndividualFilesArg ?: false
      val settings = settingsArg ?: emptyMap()
      if (burstCount < 1 || burstCount > 30) {
        promise.reject("INVALID_BURST_COUNT", "Le nombre d'images en rafale doit être compris entre 1 et 30", null)
        return@AsyncFunction
      }

      val context = appContext.reactContext
      if (context == null) {
        promise.reject("NO_CONTEXT", "React context indisponible", null)
        return@AsyncFunction
      }

      val cameraManager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
      val cameraId = selectedCameraId ?: findCameraId(cameraManager, selectedLensFacing)
      val characteristics = cameraId?.let { cameraManager.getCameraCharacteristics(it) }

      if (cameraId == null || characteristics == null) {
        promise.reject("CAMERA_NOT_FOUND", "Aucun capteur disponible pour la capture", null)
        return@AsyncFunction
      }

      val capabilities = characteristics.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES) ?: IntArray(0)
      if (!capabilities.contains(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_RAW)) {
        promise.reject("RAW_NOT_SUPPORTED", "Le capteur sélectionné ne supporte pas la capture RAW", null)
        return@AsyncFunction
      }

      val streamMap = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
      val rawSizes = streamMap?.getOutputSizes(ImageFormat.RAW_SENSOR)
      if (rawSizes.isNullOrEmpty()) {
        promise.reject("NO_RAW_SIZE", "Aucune résolution ImageFormat.RAW_SENSOR disponible", null)
        return@AsyncFunction
      }

      val largestRawSize = rawSizes.maxByOrNull { it.width.toLong() * it.height.toLong() }!!
      Log.d(TAG, "RAW_SENSOR sélectionné: ${largestRawSize.width}x${largestRawSize.height}")

      val handler = cameraHandler
      if (handler == null) {
        promise.reject("CAMERA_NOT_READY", "L'aperçu Camera2 n'est pas encore prêt", null)
        return@AsyncFunction
      }
      if (!handler.post {
          executeBurstCapture(
            context = context,
            cameraId = cameraId,
            characteristics = characteristics,
            handler = handler,
            rawWidth = largestRawSize.width,
            rawHeight = largestRawSize.height,
            burstCount = burstCount,
            keepIndividualFiles = keepIndividualFiles,
            settings = settings,
            promise = promise
          )
        }) {
        promise.reject("CAMERA_NOT_READY", "L'aperçu Camera2 n'est pas encore prêt", null)
      }
    }
  }

  private fun findCameraId(cameraManager: CameraManager, lensFacing: Int): String? {
    for (id in cameraManager.cameraIdList) {
      val chars = cameraManager.getCameraCharacteristics(id)
      if (chars.get(CameraCharacteristics.LENS_FACING) == lensFacing) return id
    }
    return null
  }

  private fun isRawSupported(characteristics: CameraCharacteristics): Boolean {
    val capabilities =
      characteristics.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES) ?: IntArray(0)
    return capabilities.contains(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_RAW) &&
      !characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
        ?.getOutputSizes(ImageFormat.RAW_SENSOR).isNullOrEmpty()
  }

  private fun cameraState(
    ready: Boolean,
    error: String? = null,
    rawSupported: Boolean? = null
  ): Map<String, Any> = buildMap {
    put("ready", ready)
    put("facing", if (selectedLensFacing == CameraCharacteristics.LENS_FACING_FRONT) "front" else "back")
    put("rawSupported", rawSupported ?: false)
    error?.let { put("error", it) }
  }

  private fun switchCamera(promise: Promise) {
    try {
      if (activeCaptureCancel != null || pendingJpegPromise != null) {
        throw IllegalStateException("Attendez la fin de la capture en cours avant de changer de caméra")
      }
      val context = appContext.reactContext ?: throw IllegalStateException("React context indisponible")
      val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
      val targetFacing = if (selectedLensFacing == CameraCharacteristics.LENS_FACING_BACK) {
        CameraCharacteristics.LENS_FACING_FRONT
      } else {
        CameraCharacteristics.LENS_FACING_BACK
      }
      val targetCameraId = findCameraId(manager, targetFacing)
        ?: throw IllegalStateException(
          if (targetFacing == CameraCharacteristics.LENS_FACING_FRONT) {
            "Aucune caméra avant n'est disponible"
          } else {
            "Aucune caméra arrière n'est disponible"
          }
        )

      selectedLensFacing = targetFacing
      selectedCameraId = targetCameraId
      val mustWaitForClose = cameraOpening || persistentCameraDevice != null
      reopenAfterCameraClose = mustWaitForClose
      releaseCameraResources(closeReaders = true, stopThread = false)

      if (mustWaitForClose) {
        cameraOpening = true
      } else {
        initializeCameraPreview()
      }
      promise.resolve(
        mapOf(
          "facing" to if (targetFacing == CameraCharacteristics.LENS_FACING_FRONT) "front" else "back",
          "rawSupported" to isRawSupported(manager.getCameraCharacteristics(targetCameraId))
        )
      )
    } catch (e: Exception) {
      promise.reject("CAMERA_SWITCH_FAILED", e.message, e)
    }
  }

  private fun ensureCameraThread(): Handler {
    synchronized(cameraResourceLock) {
      val thread = cameraThread ?: HandlerThread("Camera2RawBurstThread").apply { start() }
        .also { cameraThread = it }
      return cameraHandler ?: Handler(thread.looper).also { cameraHandler = it }
    }
  }

  private fun resolveAfMode(characteristics: CameraCharacteristics): Int {
    val availableModes = characteristics.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES)
    if (availableModes == null || characteristics.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE) == 0f) {
      return CaptureRequest.CONTROL_AF_MODE_OFF
    }
    return when {
      CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE in availableModes ->
        CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE
      CaptureRequest.CONTROL_AF_MODE_AUTO in availableModes -> CaptureRequest.CONTROL_AF_MODE_AUTO
      CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO in availableModes ->
        CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO
      CaptureRequest.CONTROL_AF_MODE_MACRO in availableModes -> CaptureRequest.CONTROL_AF_MODE_MACRO
      else -> CaptureRequest.CONTROL_AF_MODE_OFF
    }
  }

  private fun createPreviewBuilder(
    camera: CameraDevice,
    surface: Surface,
    afMode: Int
  ): CaptureRequest.Builder = camera.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW).apply {
    addTarget(surface)
    set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO)
    set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON)
    set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, 0)
    set(CaptureRequest.CONTROL_AF_MODE, afMode)
    set(CaptureRequest.FLASH_MODE, if (torchEnabled) CaptureRequest.FLASH_MODE_TORCH else CaptureRequest.FLASH_MODE_OFF)
  }

  private fun releaseCameraResources(closeReaders: Boolean, stopThread: Boolean) {
    synchronized(cameraResourceLock) {
      cameraOpening = false
      try { persistentCaptureSession?.stopRepeating() } catch (e: Exception) {
        Log.w(TAG, "Impossible d'arrêter la session Camera2: ${e.message}", e)
      }
      try { persistentCaptureSession?.close() } catch (e: Exception) {
        Log.w(TAG, "Impossible de fermer la session Camera2: ${e.message}", e)
      }
      persistentCaptureSession = null

      try { persistentCameraDevice?.close() } catch (e: Exception) {
        Log.w(TAG, "Impossible de fermer Camera2: ${e.message}", e)
      }
      persistentCameraDevice = null
      persistentCameraId = null

      sendEvent("onRawCameraState", cameraState(ready = false))
      pendingJpegPromise?.reject("CAMERA_PAUSED", "La caméra a été mise en pause", null)
      pendingJpegPromise = null
      pendingJpegTimeout?.let { cameraHandler?.removeCallbacks(it) }
      pendingJpegTimeout = null

      if (closeReaders && !isProcessing.get()) {
        try { persistentRawReader?.close() } catch (e: Exception) {
          Log.w(TAG, "Impossible de fermer le reader RAW: ${e.message}", e)
        }
        persistentRawReader = null
        try { persistentJpegReader?.close() } catch (e: Exception) {
          Log.w(TAG, "Impossible de fermer le reader JPEG: ${e.message}", e)
        }
        persistentJpegReader = null
      }

      if (stopThread) {
        cameraThread?.quitSafely()
        cameraThread = null
        cameraHandler = null
      }
    }
  }

  @SuppressLint("MissingPermission")
  private fun initializeCameraPreview() {
    val surface = previewSurface ?: return
    if (!screenActive || appInBackground || cameraOpening || persistentCaptureSession != null) return
    val context = appContext.reactContext ?: return
    val cameraManager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
    val cameraId = selectedCameraId ?: findCameraId(cameraManager, selectedLensFacing)
    val characteristics = cameraId?.let { cameraManager.getCameraCharacteristics(it) }
    if (cameraId == null || characteristics == null) {
      val message = "Aucun capteur disponible pour l'aperçu Camera2"
      Log.e(TAG, message)
      sendEvent("onRawCameraState", cameraState(ready = false, error = message))
      return
    }
    selectedCameraId = cameraId
    val rawSupported = isRawSupported(characteristics)
    torchAvailable = characteristics.get(CameraCharacteristics.FLASH_INFO_AVAILABLE) == true
    if (!torchAvailable && torchEnabled) {
      torchEnabled = false
    }
    sendEvent("onRawCameraState", cameraState(ready = false, rawSupported = rawSupported))
    val streamMap = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
    val previewSizes = streamMap?.getOutputSizes(SurfaceTexture::class.java)
    val previewSizeCandidates = previewSizes
      ?.filter { it.width.toLong() * it.height.toLong() <= 1280L * 960L }
      .orEmpty()
    val previewSize = previewSizeCandidates
      .filter { kotlin.math.abs(it.width.toFloat() / it.height - 4f / 3f) < 0.02f }
      .maxByOrNull { it.width.toLong() * it.height.toLong() }
      ?: previewSizeCandidates.maxByOrNull { it.width.toLong() * it.height.toLong() }
      ?: previewSizes?.maxByOrNull { it.width.toLong() * it.height.toLong() }
    val rawSizes = if (rawSupported) streamMap?.getOutputSizes(ImageFormat.RAW_SENSOR) else null
    val largestRawSize = rawSizes?.maxByOrNull { it.width.toLong() * it.height.toLong() }
    val jpegSizes = streamMap?.getOutputSizes(ImageFormat.JPEG)
    val jpegSize = jpegSizes
      ?.filter { it.width.toLong() * it.height.toLong() <= 1920L * 1080L }
      ?.maxByOrNull { it.width.toLong() * it.height.toLong() }
      ?: jpegSizes?.minByOrNull { it.width.toLong() * it.height.toLong() }
    if (jpegSize == null || previewSize == null) {
      val message = "Aucun flux JPEG ou aperçu Camera2 disponible"
      Log.e(TAG, message)
      sendEvent(
        "onRawCameraState",
        cameraState(ready = false, error = message, rawSupported = rawSupported)
      )
      return
    }
    previewView?.configurePreview(
      previewSize.width,
      previewSize.height,
      characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 0,
      selectedLensFacing == CameraCharacteristics.LENS_FACING_FRONT
    )
    sensorOrientation = characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 0

    val handler = ensureCameraThread()
    val rawReader = if (rawSupported) {
      persistentRawReader ?: largestRawSize?.let {
        ImageReader.newInstance(it.width, it.height, ImageFormat.RAW_SENSOR, 12)
      }?.also { persistentRawReader = it }
    } else {
      null
    }
    val jpegReader = persistentJpegReader ?: ImageReader.newInstance(
      jpegSize.width,
      jpegSize.height,
      ImageFormat.JPEG,
      2
    ).also { persistentJpegReader = it }
    jpegReader.setOnImageAvailableListener({ reader ->
      val image = try {
        reader.acquireNextImage()
      } catch (e: Exception) {
        Log.e(TAG, "Impossible de récupérer l'image JPEG Camera2", e)
        pendingJpegPromise?.reject("JPEG_ACQUIRE_FAILED", e.message, e)
        pendingJpegPromise = null
        pendingJpegTimeout?.let { handler.removeCallbacks(it) }
        pendingJpegTimeout = null
        return@setOnImageAvailableListener
      } ?: return@setOnImageAvailableListener

      val promise = pendingJpegPromise
      pendingJpegPromise = null
      pendingJpegTimeout?.let { handler.removeCallbacks(it) }
      pendingJpegTimeout = null
      if (promise == null) {
        image.close()
        return@setOnImageAvailableListener
      }
      try {
        val bytes = image.planes.firstOrNull()?.buffer?.let { buffer ->
          ByteArray(buffer.remaining()).also(buffer::get)
        } ?: throw IllegalStateException("Le buffer de l'image JPEG est vide")
        val uri = saveJpegToMediaStore(context, bytes)
        promise.resolve(mapOf("uri" to uri.toString()))
      } catch (e: Exception) {
        Log.e(TAG, "Impossible d'enregistrer la photo JPEG", e)
        promise.reject("JPEG_SAVE_FAILED", e.message, e)
      } finally {
        image.close()
      }
    }, handler)

    val configuredSurfaces = buildList {
      add(surface)
      add(jpegReader.surface)
      rawReader?.let { add(it.surface) }
    }

    cameraOpening = true
    val openStartedAt = SystemClock.elapsedRealtime()
    try {
      cameraManager.openCamera(cameraId, object : CameraDevice.StateCallback() {
        override fun onOpened(camera: CameraDevice) {
          Log.d("RAW_TIMING", "camera_open_ms=${SystemClock.elapsedRealtime() - openStartedAt}")
          if (!screenActive || appInBackground || previewSurface !== surface || selectedCameraId != cameraId) {
            cameraOpening = false
            camera.close()
            return
          }
          persistentCameraDevice = camera
          persistentCameraId = cameraId
          val sessionStartedAt = SystemClock.elapsedRealtime()
          @Suppress("DEPRECATION")
          camera.createCaptureSession(configuredSurfaces, object : CameraCaptureSession.StateCallback() {
            override fun onConfigured(session: CameraCaptureSession) {
              Log.d("RAW_TIMING", "session_creation_ms=${SystemClock.elapsedRealtime() - sessionStartedAt}")
              if (!screenActive || appInBackground || previewSurface !== surface || selectedCameraId != cameraId) {
                cameraOpening = false
                session.close()
                camera.close()
                return
              }
              cameraOpening = false
              persistentCaptureSession = session
              try {
                val previewRequest = createPreviewBuilder(camera, surface, resolveAfMode(characteristics)).build()
                session.setRepeatingRequest(previewRequest, null, handler)
                sendEvent("onRawCameraState", cameraState(ready = true, rawSupported = rawSupported))
                Log.d("RAW_TIMING", "camera_preview_ready_ms=${SystemClock.elapsedRealtime() - openStartedAt}")
              } catch (e: Exception) {
                Log.e(TAG, "Impossible de démarrer l'aperçu Camera2", e)
                sendEvent(
                  "onRawCameraState",
                  cameraState(
                    ready = false,
                    error = e.message ?: "Aperçu Camera2 indisponible",
                    rawSupported = rawSupported
                  )
                )
                releaseCameraResources(closeReaders = false, stopThread = false)
              }
            }

            override fun onConfigureFailed(session: CameraCaptureSession) {
              cameraOpening = false
              session.close()
              camera.close()
              Log.e(TAG, "Échec de configuration de la session aperçu/JPEG/RAW")
              sendEvent(
                "onRawCameraState",
                cameraState(
                  ready = false,
                  error = "Échec de configuration de la caméra",
                  rawSupported = rawSupported
                )
              )
            }

            override fun onClosed(session: CameraCaptureSession) {
              if (persistentCaptureSession === session) persistentCaptureSession = null
            }
          }, handler)
        }

        override fun onDisconnected(camera: CameraDevice) {
          cameraOpening = false
          camera.close()
          if (persistentCameraDevice === camera) persistentCameraDevice = null
          sendEvent("onRawCameraState", cameraState(ready = false, error = "La caméra a été déconnectée"))
        }

        override fun onError(camera: CameraDevice, error: Int) {
          cameraOpening = false
          camera.close()
          Log.e(TAG, "Erreur ouverture caméra pour l'aperçu: $error")
          sendEvent(
            "onRawCameraState",
            cameraState(ready = false, error = "Erreur d'ouverture de la caméra ($error)")
          )
        }

        override fun onClosed(camera: CameraDevice) {
          if (reopenAfterCameraClose) {
            reopenAfterCameraClose = false
            cameraOpening = false
            initializeCameraPreview()
          }
        }
      }, handler)
    } catch (e: Exception) {
      cameraOpening = false
      Log.e(TAG, "Impossible d'ouvrir Camera2 pour l'aperçu", e)
      reopenAfterCameraClose = false
      sendEvent(
        "onRawCameraState",
        cameraState(ready = false, error = e.message ?: "Ouverture Camera2 impossible")
      )
    }
  }

  private fun logCaptureResult(stage: String, result: TotalCaptureResult, afWaitMs: Long? = null) {
    Log.d(
      "RAW_CAPTURE",
      "stage=$stage frame=${result.frameNumber} af_wait_ms=${afWaitMs ?: "non_mesure"} " +
        "CONTROL_AF_MODE=${result.get(CaptureResult.CONTROL_AF_MODE)} " +
        "CONTROL_AF_STATE=${result.get(CaptureResult.CONTROL_AF_STATE)} " +
        "LENS_FOCUS_DISTANCE=${result.get(CaptureResult.LENS_FOCUS_DISTANCE)} " +
        "LENS_STATE=${result.get(CaptureResult.LENS_STATE)} " +
        "SENSOR_EXPOSURE_TIME_ns=${result.get(CaptureResult.SENSOR_EXPOSURE_TIME)} " +
        "SENSOR_SENSITIVITY=${result.get(CaptureResult.SENSOR_SENSITIVITY)} " +
        "SENSOR_FRAME_DURATION_ns=${result.get(CaptureResult.SENSOR_FRAME_DURATION)} " +
        "LENS_OPTICAL_STABILIZATION_MODE=${result.get(CaptureResult.LENS_OPTICAL_STABILIZATION_MODE)} " +
        "CONTROL_VIDEO_STABILIZATION_MODE=${result.get(CaptureResult.CONTROL_VIDEO_STABILIZATION_MODE)}"
    )
  }

  private fun captureJpeg(promise: Promise) {
    val context = appContext.reactContext
    if (context == null) {
      promise.reject("NO_CONTEXT", "React context indisponible", null)
      return
    }
    val camera = persistentCameraDevice
    val session = persistentCaptureSession
    val reader = persistentJpegReader
    val handler = cameraHandler
    if (camera == null || session == null || reader == null || handler == null) {
      promise.reject("CAMERA_NOT_READY", "L'aperçu Camera2 n'est pas encore prêt", null)
      return
    }
    if (pendingJpegPromise != null || activeCaptureCancel != null) {
      promise.reject("JPEG_CAPTURE_BUSY", "Une capture est déjà en cours", null)
      return
    }
    pendingJpegPromise = promise
    val timeout = Runnable {
      if (pendingJpegPromise === promise) {
        pendingJpegPromise = null
        pendingJpegTimeout = null
        promise.reject("JPEG_CAPTURE_TIMEOUT", "La capture JPEG a dépassé 10 secondes", null)
      }
    }
    pendingJpegTimeout = timeout
    handler.postDelayed(timeout, 10_000)
    try {
      val request = camera.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE).apply {
        addTarget(reader.surface)
        set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO)
        set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON)
        set(CaptureRequest.FLASH_MODE, if (torchEnabled) CaptureRequest.FLASH_MODE_TORCH else CaptureRequest.FLASH_MODE_OFF)
        set(CaptureRequest.JPEG_QUALITY, 95.toByte())
        val displayRotation = (context
          .getSystemService(Context.WINDOW_SERVICE) as? android.view.WindowManager)
          ?.defaultDisplay
          ?.rotation ?: Surface.ROTATION_0
        val displayDegrees = when (displayRotation) {
          Surface.ROTATION_90 -> 90
          Surface.ROTATION_180 -> 180
          Surface.ROTATION_270 -> 270
          else -> 0
        }
        val baseOrientation = (sensorOrientation + displayDegrees + 360) % 360
        val orientation = if (selectedLensFacing == CameraCharacteristics.LENS_FACING_FRONT) {
          (360 - baseOrientation) % 360
        } else {
          (baseOrientation) % 360
        }
        set(CaptureRequest.JPEG_ORIENTATION, orientation)
      }.build()
      session.capture(request, object : CameraCaptureSession.CaptureCallback() {
        override fun onCaptureCompleted(
          session: CameraCaptureSession,
          request: CaptureRequest,
          result: TotalCaptureResult
        ) {
          logCaptureResult("JPEG", result)
        }

        override fun onCaptureFailed(
          session: CameraCaptureSession,
          request: CaptureRequest,
          failure: CaptureFailure
        ) {
          pendingJpegPromise?.reject(
            "JPEG_CAPTURE_FAILED",
            "La capture JPEG a échoué (raison ${failure.reason})",
            null
          )
          pendingJpegPromise = null
          pendingJpegTimeout?.let { handler.removeCallbacks(it) }
          pendingJpegTimeout = null
        }
      }, handler)
    } catch (e: Exception) {
      pendingJpegPromise = null
      handler.removeCallbacks(timeout)
      pendingJpegTimeout = null
      promise.reject("JPEG_CAPTURE_FAILED", e.message, e)
    }
  }

  private fun saveJpegToMediaStore(context: Context, bytes: ByteArray): Uri {
    val fileName = "IMG_${System.currentTimeMillis()}.jpg"
    val legacyDirectory = File(
      Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DCIM),
      "MonApp"
    )
    if (
      Build.VERSION.SDK_INT < Build.VERSION_CODES.Q &&
      !legacyDirectory.mkdirs() &&
      !legacyDirectory.isDirectory
    ) {
      throw IllegalStateException("Impossible de créer l'album DCIM/MonApp")
    }
    val values = ContentValues().apply {
      put(MediaStore.MediaColumns.DISPLAY_NAME, fileName)
      put(MediaStore.MediaColumns.MIME_TYPE, "image/jpeg")
      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
        put(MediaStore.MediaColumns.RELATIVE_PATH, "DCIM/MonApp")
        put(MediaStore.MediaColumns.IS_PENDING, 1)
      } else {
        put(MediaStore.MediaColumns.DATA, File(legacyDirectory, fileName).absolutePath)
      }
    }
    val resolver = context.contentResolver
    val uri = resolver.insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, values)
      ?: throw IllegalStateException("MediaStore n'a pas créé l'entrée JPEG")
    try {
      resolver.openOutputStream(uri)?.use { it.write(bytes) }
        ?: throw IllegalStateException("Impossible d'ouvrir la destination JPEG")
      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
        val published = ContentValues().apply { put(MediaStore.MediaColumns.IS_PENDING, 0) }
        if (resolver.update(uri, published, null, null) == 0) {
          throw IllegalStateException("Impossible de publier la photo JPEG dans l'album")
        }
      }
      return uri
    } catch (e: Exception) {
      if (resolver.delete(uri, null, null) == 0) {
        Log.w(TAG, "Impossible de supprimer la photo JPEG partielle: $uri")
      }
      throw e
    }
  }

  private fun executeBurstCapture(
    context: Context,
    cameraId: String,
    characteristics: CameraCharacteristics,
    handler: Handler,
    rawWidth: Int,
    rawHeight: Int,
    burstCount: Int,
    keepIndividualFiles: Boolean,
    settings: Map<String, Any?>,
    promise: Promise
  ) {
    if (activeCaptureCancel != null || pendingJpegPromise != null) {
      promise.reject("RAW_CAPTURE_BUSY", "Une capture est déjà en cours", null)
      return
    }
    if (isProcessing.get()) {
      promise.reject("RAW_PROCESSING", "La rafale précédente est encore en cours de traitement", null)
      return
    }
    val camera = persistentCameraDevice
    val session = persistentCaptureSession
    val surface = previewSurface
    if (camera == null || session == null || surface == null || persistentCameraId != cameraId ||
      !screenActive || appInBackground || releaseRequested
    ) {
      promise.reject("CAMERA_NOT_READY", "L'aperçu Camera2 n'est pas encore prêt", null)
      return
    }
    val rawReader = persistentRawReader
    if (rawReader == null) {
      promise.reject("RAW_CAMERA_NOT_READY", "Le flux RAW Camera2 n'est pas configuré", null)
      return
    }

    val afMode = resolveAfMode(characteristics)
    val hasAutofocus = afMode != CaptureRequest.CONTROL_AF_MODE_OFF
    val imageMap = ConcurrentHashMap<Long, Image>()
    val resultMap = ConcurrentHashMap<Long, TotalCaptureResult>()
    val frames = mutableListOf<RawCaptureFrame>()
    val framesLock = Any()
    val finished = AtomicBoolean(false)
    val captureStartedAt = AtomicLong(0L)
    var exposureTiming: RawExposureTiming? = null
    var operationTimeout: Runnable? = null
    var convergenceTimeout: Runnable? = null
    var afStartedAt: Long? = null
    var afWaitMs: Long? = null
    var previewNeedsRestore = false
    var burstSubmitted = false

    fun finishAfWait(outcome: String) {
      val startedAt = afStartedAt ?: return
      if (afWaitMs != null) return
      afWaitMs = SystemClock.elapsedRealtime() - startedAt
      Log.d("RAW_CAPTURE", "stage=RAW_AF outcome=$outcome af_wait_ms=$afWaitMs")
    }

    fun restorePreview(abortBurst: Boolean) {
      operationTimeout?.let { handler.removeCallbacks(it) }
      convergenceTimeout?.let { handler.removeCallbacks(it) }
      if (!previewNeedsRestore || persistentCaptureSession !== session || previewSurface !== surface ||
        !screenActive || appInBackground || releaseRequested
      ) return

      if (abortBurst && burstSubmitted) {
        try {
          session.abortCaptures()
        } catch (e: Exception) {
          Log.w("RAW_CAPTURE", "Échec de l'annulation de la rafale RAW", e)
        }
      }
      try {
        val builder = createPreviewBuilder(camera, surface, afMode)
        if (afStartedAt != null) {
          builder.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_CANCEL)
          session.capture(builder.build(), null, handler)
          builder.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE)
        }
        session.setRepeatingRequest(builder.build(), null, handler)
      } catch (e: Exception) {
        Log.w("RAW_CAPTURE", "Échec de la reprise de l'aperçu Camera2", e)
        synchronized(cameraResourceLock) {
          if (persistentCaptureSession === session && persistentCameraDevice === camera &&
            previewSurface === surface && screenActive && !appInBackground && !releaseRequested
          ) {
            reopenAfterCameraClose = true
            releaseCameraResources(closeReaders = false, stopThread = false)
            cameraOpening = true
          }
        }
      }
    }

    fun closePendingImages() {
      imageMap.values.forEach { image ->
        try { image.close() } catch (e: Exception) {
          Log.w(TAG, "Erreur fermeture d'une image RAW en attente: ${e.message}", e)
        }
      }
      imageMap.clear()
      resultMap.clear()
    }

    fun finishWithError(code: String, message: String) {
      if (!finished.compareAndSet(false, true)) return
      finishAfWait(code)
      closePendingImages()
      synchronized(framesLock) {
        frames.forEach { frame ->
          try { frame.image.close() } catch (e: Exception) {
            Log.w(TAG, "Erreur fermeture d'une image RAW capturee: ${e.message}", e)
          }
        }
        frames.clear()
      }
      restorePreview(abortBurst = true)
      activeCaptureCancel = null
      promise.reject(code, message, null)
    }

    activeCaptureCancel = {
      handler.post {
        finishWithError("RAW_CAPTURE_CANCELLED", "La capture RAW a été annulée car l'aperçu a été fermé")
      }
    }

    val burstDeadline = Runnable {
      finishWithError("BURST_TIMEOUT", "La capture de la rafale RAW a depasse le delai maximal (20s)")
    }
    operationTimeout = burstDeadline
    handler.postDelayed(burstDeadline, 20_000)

    fun processMatch(image: Image, result: TotalCaptureResult) {
      if (finished.get()) {
        image.close()
        return
      }
      val plane = image.planes.firstOrNull()
      if (plane == null) {
        image.close()
        finishWithError("RAW_PLANE_MISSING", "Le buffer RAW de la camera est absent")
        return
      }
      val frame = RawCaptureFrame(
        image = image,
        result = result,
        pixels = plane.buffer.slice().order(ByteOrder.nativeOrder()),
        rowStride = plane.rowStride,
        pixelStride = plane.pixelStride
      )
      synchronized(framesLock) {
        frames.add(frame)
        if (frames.size != burstCount || !finished.compareAndSet(false, true)) return
        Log.d("RAW_TIMING", "capture_images_ms=${SystemClock.elapsedRealtime() - captureStartedAt.get()}")
        isProcessing.set(true)
        restorePreview(abortBurst = false)
        activeCaptureCancel = null
        val capturedFrames = frames.toList()
        promise.resolve(mapOf("status" to "capture_completed", "count" to burstCount))
        processingExecutor.execute {
          try {
            val resultMap = fuseAndSaveRawBurst(
              context = context,
              cameraId = cameraId,
              characteristics = characteristics,
              frames = capturedFrames,
              width = rawWidth,
              height = rawHeight,
              keepIndividualFiles = keepIndividualFiles,
              settings = settings,
              exposureTiming = exposureTiming
                ?: throw IllegalStateException("Les paramètres d'exposition RAW sont indisponibles")
            )
            sendEvent("onRawProcessingComplete", resultMap)
          } catch (e: Exception) {
            Log.e(TAG, "Erreur traitement arriere-plan RAW: ${e.message}", e)
            sendEvent(
              "onRawProcessingError",
              mapOf("message" to (e.message ?: "Erreur inconnue de fusion ou d'enregistrement RAW"))
            )
          } finally {
            capturedFrames.forEach { frame ->
              try { frame.image.close() } catch (e: Exception) {
                Log.w(TAG, "Erreur fermeture d'une image RAW traitee: ${e.message}", e)
              }
            }
            synchronized(framesLock) { frames.clear() }
            closePendingImages()
            isProcessing.set(false)
            if (releaseRequested) {
              releaseCameraResources(closeReaders = true, stopThread = true)
            }
          }
        }
      }
    }

    fun startSessionCapture() {
      if (finished.get()) return
      val previewBuilder = createPreviewBuilder(camera, surface, afMode).apply {
        set(CaptureRequest.CONTROL_AWB_MODE, CaptureRequest.CONTROL_AWB_MODE_AUTO)
        if (hasAutofocus) set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE)
      }
      var captureStarted = false
      val convergenceStartedAt = SystemClock.elapsedRealtime()
      var afStartRequest: CaptureRequest? = null
      var afStartFrameNumber: Long? = null

      fun startBurstCapture(previewResult: TotalCaptureResult) {
        if (captureStarted || finished.get()) return
        captureStarted = true
        convergenceTimeout?.let { handler.removeCallbacks(it) }
        Log.d("RAW_TIMING", "af_ae_wait_ms=${SystemClock.elapsedRealtime() - convergenceStartedAt}")
        try {
          val previewExposureNs = previewResult.get(CaptureResult.SENSOR_EXPOSURE_TIME)
            ?: throw IllegalStateException("Le résultat aperçu ne contient pas SENSOR_EXPOSURE_TIME")
          val sensitivityIso = previewResult.get(CaptureResult.SENSOR_SENSITIVITY)
            ?: throw IllegalStateException("Le résultat aperçu ne contient pas SENSOR_SENSITIVITY")
          require(previewExposureNs > 0L) { "SENSOR_EXPOSURE_TIME doit être positif" }
          val exposureRange = characteristics.get(CameraCharacteristics.SENSOR_INFO_EXPOSURE_TIME_RANGE)
            ?: throw IllegalStateException("SENSOR_INFO_EXPOSURE_TIME_RANGE est indisponible")
          val previewExposureMs = previewExposureNs / 1_000_000.0
          val exposureFactor = maxOf(1.0, minOf(1.5, 33.0 / previewExposureMs))
          val exposureTimeNs = (previewExposureNs * exposureFactor)
            .toLong()
            .coerceIn(exposureRange.lower, exposureRange.upper)
          exposureTiming = RawExposureTiming(
            previewExposureMs = previewExposureMs,
            exposureFactor = exposureFactor,
            exposureTimeNs = exposureTimeNs,
            sensitivityIso = sensitivityIso,
            previewResult = previewResult
          )
          val requests = ArrayList<CaptureRequest>(burstCount)
          repeat(burstCount) {
            requests.add(camera.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE).apply {
              addTarget(rawReader.surface)
              set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO)
              set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_OFF)
              set(CaptureRequest.FLASH_MODE, if (torchEnabled) CaptureRequest.FLASH_MODE_TORCH else CaptureRequest.FLASH_MODE_OFF)
              set(CaptureRequest.SENSOR_EXPOSURE_TIME, exposureTimeNs)
              set(CaptureRequest.SENSOR_SENSITIVITY, sensitivityIso)
              set(CaptureRequest.SENSOR_FRAME_DURATION, exposureTimeNs)
              set(CaptureRequest.CONTROL_AWB_LOCK, true)
              set(CaptureRequest.CONTROL_AF_MODE, afMode)
              if (hasAutofocus) set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE)
              set(CaptureRequest.NOISE_REDUCTION_MODE, CaptureRequest.NOISE_REDUCTION_MODE_OFF)
              set(CaptureRequest.EDGE_MODE, CaptureRequest.EDGE_MODE_OFF)
            }.build())
          }
          captureStartedAt.set(SystemClock.elapsedRealtime())
          session.captureBurst(requests, object : CameraCaptureSession.CaptureCallback() {
            override fun onCaptureCompleted(
              session: CameraCaptureSession,
              request: CaptureRequest,
              result: TotalCaptureResult
            ) {
              if (finished.get()) return
              logCaptureResult("RAW", result, afWaitMs)
              val afState = result.get(CaptureResult.CONTROL_AF_STATE)
              if (hasAutofocus && afState != null && afState != CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED) {
                finishWithError("RAW_AF_LOCK_LOST", "Le verrouillage de la mise au point a été perdu pendant la rafale")
                return
              }
              val timestamp = result.get(CaptureResult.SENSOR_TIMESTAMP)
              if (timestamp == null) {
                finishWithError("MISSING_SENSOR_TIMESTAMP", "Le resultat de capture ne contient pas SENSOR_TIMESTAMP")
                return
              }
              val matchingImage = imageMap.remove(timestamp)
              if (matchingImage != null) processMatch(matchingImage, result) else resultMap[timestamp] = result
            }

            override fun onCaptureFailed(
              session: CameraCaptureSession,
              request: CaptureRequest,
              failure: CaptureFailure
            ) {
              finishWithError("RAW_CAPTURE_FAILED", "Echec d'une image de la rafale RAW (raison ${failure.reason})")
            }

            override fun onCaptureSequenceAborted(session: CameraCaptureSession, sequenceId: Int) {
              finishWithError("RAW_CAPTURE_ABORTED", "La sequence de capture RAW a ete interrompue")
            }
          }, handler)
          burstSubmitted = true
        } catch (e: Exception) {
          finishWithError("RAW_CAPTURE_FAILED", "Impossible de lancer la rafale RAW: ${e.message}")
        }
      }

      val aeDeadline = Runnable {
        finishWithError("AE_CONVERGENCE_TIMEOUT", "La mesure AE n'a pas convergé")
      }
      val afDeadline = Runnable {
        finishWithError("RAW_AF_TIMEOUT", "L'autofocus n'a pas verrouillé la mise au point dans le délai imparti")
      }
      var afStartSequenceId: Int? = null
      val focusCallback = object : CameraCaptureSession.CaptureCallback() {
        override fun onCaptureStarted(
          session: CameraCaptureSession,
          request: CaptureRequest,
          timestamp: Long,
          frameNumber: Long
        ) {
          if (request === afStartRequest) afStartFrameNumber = frameNumber
        }

        override fun onCaptureCompleted(
          session: CameraCaptureSession,
          request: CaptureRequest,
          result: TotalCaptureResult
        ) {
          if (captureStarted || finished.get()) return

          val afStartTime = afStartedAt
          if (afStartTime != null) {
            val triggerFrame = afStartFrameNumber ?: return
            // Les résultats des images précédant START peuvent arriver pendant l'attente AF.
            if (result.frameNumber < triggerFrame) return
            logCaptureResult("RAW_AF", result, SystemClock.elapsedRealtime() - afStartTime)
            when (result.get(CaptureResult.CONTROL_AF_STATE)) {
              CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED -> {
                finishAfWait("FOCUSED_LOCKED")
                startBurstCapture(result)
              }
              CaptureResult.CONTROL_AF_STATE_NOT_FOCUSED_LOCKED ->
                finishWithError("RAW_AF_NOT_FOCUSED", "L'autofocus a terminé sans réussir la mise au point")
            }
            return
          }

          val aeState = result.get(CaptureResult.CONTROL_AE_STATE)
          val aeReady = aeState == CaptureResult.CONTROL_AE_STATE_CONVERGED ||
            aeState == CaptureResult.CONTROL_AE_STATE_LOCKED ||
            aeState == CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED
          if (!aeReady) return
          handler.removeCallbacks(aeDeadline)
          if (!hasAutofocus) {
            afWaitMs = 0L
            logCaptureResult("RAW_AF_OFF", result, afWaitMs)
            startBurstCapture(result)
            return
          }

          try {
            previewBuilder.set(CaptureRequest.CONTROL_AE_LOCK, true)
            previewBuilder.set(CaptureRequest.CONTROL_AWB_LOCK, true)
            previewBuilder.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_START)
            val triggerRequest = previewBuilder.build()
            afStartRequest = triggerRequest
            afStartedAt = SystemClock.elapsedRealtime()
            convergenceTimeout = afDeadline
            handler.postDelayed(afDeadline, 3_000)
            afStartSequenceId = session.capture(triggerRequest, this, handler)
            previewBuilder.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE)
            session.setRepeatingRequest(previewBuilder.build(), this, handler)
          } catch (e: Exception) {
            finishWithError("RAW_AF_TRIGGER_FAILED", "Impossible de démarrer l'autofocus : ${e.message}")
          }
        }

        override fun onCaptureFailed(
          session: CameraCaptureSession,
          request: CaptureRequest,
          failure: CaptureFailure
        ) {
          if (!captureStarted && request === afStartRequest) {
            finishWithError("RAW_AF_TRIGGER_FAILED", "La requête autofocus a échoué (raison ${failure.reason})")
          }
        }

        override fun onCaptureSequenceAborted(session: CameraCaptureSession, sequenceId: Int) {
          if (!captureStarted && sequenceId == afStartSequenceId) {
            finishWithError("RAW_AF_TRIGGER_FAILED", "La requête autofocus a été interrompue")
          }
        }
      }

      convergenceTimeout = aeDeadline
      handler.postDelayed(aeDeadline, 1_000)
      previewNeedsRestore = true
      session.setRepeatingRequest(previewBuilder.build(), focusCallback, handler)
    }

    try {
      rawReader.setOnImageAvailableListener({ reader ->
        val image = try {
          reader.acquireNextImage()
        } catch (e: Exception) {
          finishWithError("RAW_IMAGE_ACQUIRE_FAILED", "Impossible de récupérer une image RAW : ${e.message}")
          return@setOnImageAvailableListener
        } ?: return@setOnImageAvailableListener
        if (finished.get() || !burstSubmitted) {
          image.close()
          return@setOnImageAvailableListener
        }
        val timestamp = image.timestamp
        val matchingResult = resultMap.remove(timestamp)
        if (matchingResult != null) processMatch(image, matchingResult) else imageMap[timestamp] = image
      }, handler)
      startSessionCapture()
    } catch (e: Exception) {
      finishWithError("PREVIEW_REQUEST_FAILED", "Impossible de préparer la capture RAW : ${e.message}")
    }
  }

  private fun fuseAndSaveRawBurst(
    context: Context,
    cameraId: String,
    characteristics: CameraCharacteristics,
    frames: List<RawCaptureFrame>,
    width: Int,
    height: Int,
    keepIndividualFiles: Boolean,
    settings: Map<String, Any?>,
    exposureTiming: RawExposureTiming
  ): Map<String, Any> {
    require(frames.size >= 2) { "La fusion nécessite au moins deux images RAW" }
    val firstFrame = frames.first()
    require(frames.all {
      it.rowStride == firstFrame.rowStride && it.pixelStride == firstFrame.pixelStride
    }) { "Les buffers RAW de la rafale ont des dispositions incompatibles" }

    val timestamp = System.currentTimeMillis()
    val captureDiagnosticsStarted = SystemClock.elapsedRealtimeNanos()
    val sensorCfa = characteristics.get(CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT)
    val qualityCfa = when (sensorCfa) {
      CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB -> 0
      CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GRBG -> 1
      CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GBRG -> 2
      CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_BGGR -> 3
      else -> -1
    }
    val cfaPattern = listOf("RGGB", "GRBG", "GBRG", "BGGR").getOrElse(qualityCfa) { "RGGB" }
    val sensorBlackPattern = readBlackLevelPattern(characteristics)
    val sensorInfoWhiteLevel = readSensorInfoWhiteLevel(characteristics)
    val qualityWhite = if (sensorInfoWhiteLevel > 0) sensorInfoWhiteLevel else Float.NaN
    val qualityBlack = if (characteristics.get(CameraCharacteristics.SENSOR_BLACK_LEVEL_PATTERN) != null) {
      sensorBlackPattern.average().toFloat()
    } else {
      Float.NaN
    }
    val previewResult = exposureTiming.previewResult
    Log.d(
      QUALITY_TAG,
      "burst=$timestamp stage=capture_summary camera_id=$cameraId frames=${frames.size} " +
        "width=$width height=$height cfa=${if (qualityCfa >= 0) cfaPattern else "unknown"} " +
        "black_pattern=${sensorBlackPattern.joinToString(",")} diagnostic_black=$qualityBlack " +
        "white=$qualityWhite preview_ms=${exposureTiming.previewExposureMs} " +
        "requested_exposure_ns=${exposureTiming.exposureTimeNs} requested_iso=${exposureTiming.sensitivityIso} " +
        "preview_frame=${previewResult.frameNumber} preview_af=${previewResult.get(CaptureResult.CONTROL_AF_STATE)} " +
        "preview_lens_state=${previewResult.get(CaptureResult.LENS_STATE)} " +
        "preview_focus_distance=${previewResult.get(CaptureResult.LENS_FOCUS_DISTANCE)} " +
        "min_focus=${characteristics.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE)} " +
        "focus_calibration=${characteristics.get(CameraCharacteristics.LENS_INFO_FOCUS_DISTANCE_CALIBRATION)}"
    )
    val noiseProfiles = Array(frames.size) { index ->
      val frame = frames[index]
      val result = frame.result
      val profile = result.get(CaptureResult.SENSOR_NOISE_PROFILE)?.let { coefficients ->
        // JNI consumes (S, O) pairs in Camera2 CFA order.
        DoubleArray(coefficients.size * 2) { entry ->
          val pair = coefficients[entry / 2]
          if (entry % 2 == 0) pair.first else pair.second
        }
      }
      Log.d(
        QUALITY_TAG,
        "burst=$timestamp stage=capture frame=$index camera_frame=${result.frameNumber} " +
          "sensor_timestamp_ns=${result.get(CaptureResult.SENSOR_TIMESTAMP)} " +
          "width=${frame.image.width} height=${frame.image.height} " +
          "row_stride=${frame.rowStride} pixel_stride=${frame.pixelStride} " +
          "iso=${result.get(CaptureResult.SENSOR_SENSITIVITY)} " +
          "exposure_ns=${result.get(CaptureResult.SENSOR_EXPOSURE_TIME)} " +
          "frame_duration_ns=${result.get(CaptureResult.SENSOR_FRAME_DURATION)} " +
          "rolling_shutter_ns=${result.get(CaptureResult.SENSOR_ROLLING_SHUTTER_SKEW)} " +
          "af_mode=${result.get(CaptureResult.CONTROL_AF_MODE)} af_state=${result.get(CaptureResult.CONTROL_AF_STATE)} " +
          "af_regions=${result.get(CaptureResult.CONTROL_AF_REGIONS)?.joinToString(",")} " +
          "ae_mode=${result.get(CaptureResult.CONTROL_AE_MODE)} ae_state=${result.get(CaptureResult.CONTROL_AE_STATE)} " +
          "color_gains=${result.get(CaptureResult.COLOR_CORRECTION_GAINS)} " +
          "focus_distance=${result.get(CaptureResult.LENS_FOCUS_DISTANCE)} " +
          "lens_state=${result.get(CaptureResult.LENS_STATE)} focal_length=${result.get(CaptureResult.LENS_FOCAL_LENGTH)} " +
          "aperture=${result.get(CaptureResult.LENS_APERTURE)} ois=${result.get(CaptureResult.LENS_OPTICAL_STABILIZATION_MODE)} " +
          "black_dynamic=${result.get(CaptureResult.SENSOR_DYNAMIC_BLACK_LEVEL)?.joinToString(",")} " +
          "white_dynamic=${result.get(CaptureResult.SENSOR_DYNAMIC_WHITE_LEVEL)} " +
          "noise_profile=${profile?.joinToString(",")}"
      )
      profile
    }
    val captureDiagnosticsMs = (SystemClock.elapsedRealtimeNanos() - captureDiagnosticsStarted) / 1_000_000.0
    Log.d(QUALITY_TAG, "burst=$timestamp stage=capture_diagnostics overhead_ms=$captureDiagnosticsMs")

    val outputSize = Math.multiplyExact(Math.multiplyExact(width, height), 2)
    val outputBuffer = ByteBuffer.allocateDirect(outputSize).order(ByteOrder.nativeOrder())
    val inputBuffers = Array(frames.size) { frames[it].pixels.duplicate() }
    val startedAt = SystemClock.elapsedRealtime()
    val referenceIndex = nativeFuseRawFrames(
      inputBuffers,
      outputBuffer,
      width,
      height,
      firstFrame.rowStride,
      firstFrame.pixelStride,
      timestamp,
      qualityCfa,
      qualityBlack,
      qualityWhite,
      noiseProfiles
    )
    val fusionTimeMs = SystemClock.elapsedRealtime() - startedAt
    Log.d("RAW_TIMING", "fusion_cpp_ms=$fusionTimeMs")
    require(referenceIndex in frames.indices) {
      "Le moteur de fusion natif a échoué (code $referenceIndex)"
    }

    val reference = frames[referenceIndex]
    val fusedFileName = "RAW_${timestamp}_fused.dng"
    val resolver = context.contentResolver
    val insertedUris = mutableListOf<Uri>()
    val legacyDirectory = File(
      Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DCIM),
      "MonApp/RAW"
    )

    if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q && !legacyDirectory.mkdirs() && !legacyDirectory.isDirectory) {
      throw IllegalStateException("Impossible de créer le dossier DCIM/MonApp/RAW")
    }

    val dngWriteStartedAt = SystemClock.elapsedRealtime()
    try {
      writeDngToMediaStore(context, legacyDirectory, fusedFileName, insertedUris) { output ->
        DngCreator(characteristics, reference.result).use { creator ->
          creator.setOrientation(sensorExifOrientation(characteristics))
          outputBuffer.position(0)
          creator.writeByteBuffer(output, Size(width, height), outputBuffer, 0L)
        }
      }

      if (keepIndividualFiles) {
        frames.forEachIndexed { index, frame ->
          val individualName = "RAW_${timestamp}_${index + 1}.dng"
          writeDngToMediaStore(context, legacyDirectory, individualName, insertedUris) { output ->
            DngCreator(characteristics, frame.result).use { creator ->
              creator.setOrientation(sensorExifOrientation(characteristics))
              creator.writeImage(output, frame.image)
            }
          }
        }
      }

      publishRawFiles(context, insertedUris)
    } catch (e: Exception) {
      Log.d("RAW_TIMING", "dng_write_ms=${SystemClock.elapsedRealtime() - dngWriteStartedAt}")
      insertedUris.forEach { uri ->
        if (resolver.delete(uri, null, null) == 0) {
          Log.w(TAG, "Impossible de supprimer l'entrée MediaStore partielle: $uri")
        }
      }
      throw e
    }
    Log.d("RAW_TIMING", "dng_write_ms=${SystemClock.elapsedRealtime() - dngWriteStartedAt}")

    val colorCalibration = resolveColorCalibration(reference.result)
    val gains = colorCalibration.gains
    val colorMatrix = colorCalibration.matrix
    val rawMinMax = computeRawMinMax(outputBuffer, width, height)
    Log.d(
      "RAW_TIMING",
      "t_ms=${exposureTiming.previewExposureMs} a=${exposureTiming.exposureFactor} " +
        "a_times_t_ms=${exposureTiming.exposureTimeNs / 1_000_000.0} " +
        "iso=${exposureTiming.sensitivityIso} raw_buffer_max=${rawMinMax.second}"
    )
    val sensorDynamicBlackLevel = readDynamicBlackLevel(reference.result)
    val sensorDynamicWhiteLevel = readDynamicWhiteLevel(reference.result)
    val effectiveBlackLevel = resolveEffectiveBlackLevel(
      rawMinMax = rawMinMax,
      blackPatternValues = sensorBlackPattern,
      dynamicBlackValues = sensorDynamicBlackLevel,
      cfaPattern = cfaPattern
    )
    val effectiveWhiteLevel = resolveEffectiveWhiteLevel(
      rawMinMax = rawMinMax,
      sensorInfoWhiteLevel = sensorInfoWhiteLevel,
      dynamicWhiteLevel = sensorDynamicWhiteLevel
    )
    val meanBeforeGain = computeCfaMeanBeforeGain(outputBuffer, width, height, cfaPattern, effectiveBlackLevel, effectiveWhiteLevel)
    val meanAfterGain = computeCfaMeanAfterGain(outputBuffer, width, height, cfaPattern, gains, effectiveBlackLevel, effectiveWhiteLevel)
    val cfaRawMean = computeCfaRawMeanBeforeBlackSubtraction(outputBuffer, width, height, cfaPattern)
    val rawBlackPatternLog = sensorBlackPattern.joinToString(",")
    val rawDynamicBlackLog = sensorDynamicBlackLevel.joinToString(",")
    Log.d(
      "DEVELOP",
      "source=${colorCalibration.source} " +
        "gains=[${gains[0]},${gains[1]},${gains[2]},${gains[3]}] " +
        "matrix=[${colorMatrix.joinToString(",")}] " +
        "cfa_pattern=${cfaPattern} cfa_channel_rule=${describeCfaPattern(cfaPattern)} " +
        "mean_rgb_before=${meanBeforeGain.r},${meanBeforeGain.gr},${meanBeforeGain.gb},${meanBeforeGain.b} " +
        "mean_rgb_after_gain=${meanAfterGain.r},${meanAfterGain.gr},${meanAfterGain.gb},${meanAfterGain.b} " +
        "SENSOR_BLACK_LEVEL_PATTERN=[${rawBlackPatternLog}] " +
        "SENSOR_INFO_WHITE_LEVEL=${sensorInfoWhiteLevel} " +
        "SENSOR_DYNAMIC_BLACK_LEVEL=[${rawDynamicBlackLog}] " +
        "SENSOR_DYNAMIC_WHITE_LEVEL=${sensorDynamicWhiteLevel} " +
        "raw_buffer_min=${rawMinMax.first} raw_buffer_max=${rawMinMax.second} " +
        "effective_black=${effectiveBlackLevel} effective_white=${effectiveWhiteLevel} " +
        "raw_cfa_mean_before_black_sub=R=${cfaRawMean.r},Gr=${cfaRawMean.gr},Gb=${cfaRawMean.gb},B=${cfaRawMean.b} " +
        "raw_cfa_mean_after_black_sub=R=${meanBeforeGain.r},Gr=${meanBeforeGain.gr},Gb=${meanBeforeGain.gb},B=${meanBeforeGain.b}"
    )

    val orientation = sensorExifOrientation(characteristics)

    val compareBurst = frames.size == 8
    // Gain global, seuil des hautes lumières et grille de gains locaux du développement natif.
    val sharedToneParameters = if (compareBurst) FloatArray(2 + 16 * 12) else null

    val savedJpegUris = mutableListOf<Uri>()
    fun developAndSaveJpeg(
      rawBuffer: ByteBuffer?,
      variant: String,
      reuseToneParameters: Boolean,
      superRes: Boolean = false
    ): Uri {
      val developStartedAt = SystemClock.elapsedRealtime()
      val rgbaBytes = nativeDevelopRaw(
        rawBuffer = rawBuffer,
        width = width,
        height = height,
        cfaPattern = cfaPattern,
        blackLevel = effectiveBlackLevel,
        whiteLevel = effectiveWhiteLevel,
        gainR = gains[0],
        gainGe = gains[1],
        gainGo = gains[2],
        gainB = gains[3],
        colorMatrix = colorMatrix,
        sharedToneParameters = sharedToneParameters,
        reuseToneParameters = reuseToneParameters,
        burstBuffers = if (superRes) inputBuffers else null,
        rowStride = firstFrame.rowStride,
        pixelStride = firstFrame.pixelStride,
        referenceIndex = referenceIndex,
        noiseProfile = if (superRes) noiseProfiles[referenceIndex] else null,
        qualityBurst = timestamp,
        singleRaw = variant == "SINGLE_RAW"
      ) ?: throw IllegalStateException("nativeDevelopRaw a retourné null pour ${width}x${height}")
      val nativeDevelopMs = SystemClock.elapsedRealtime() - developStartedAt
      val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
      val jpegBytes = try {
        bitmap.copyPixelsFromBuffer(ByteBuffer.wrap(rgbaBytes))
        bitmapToJpegWithOrientation(bitmap, orientation)
      } finally {
        bitmap.recycle()
      }
      val demosaicMode = if (superRes) "super_res" else "rcd"
      Log.d(
        "RAW_TIMING",
        "burst_id=$timestamp image=$variant demosaic_mode=$demosaicMode native_develop_ms=$nativeDevelopMs " +
          "develop_ms=${SystemClock.elapsedRealtime() - developStartedAt}"
      )
      val rgbMean = rgbaMean(rgbaBytes)
      Log.d(
        "DEVELOP",
        "burst_id=$timestamp image=$variant mean_rgb_final=${rgbMean.first},${rgbMean.second},${rgbMean.third} " +
          "source=${colorCalibration.source}"
      )
      val fileName = if (compareBurst) "IMG_${timestamp}_${variant}.jpg" else "IMG_${timestamp}_bilinear.jpg"
      return saveDevelopedJpegToMediaStore(context, jpegBytes, fileName).also { savedJpegUris.add(it) }
    }

    val jpegUri = try {
      val fusedJpegUri = developAndSaveJpeg(outputBuffer, "FUSED_RAW", reuseToneParameters = false)
      if (compareBurst) {
        // Réutilise le buffer contigu après l'écriture du DNG Bayer et du JPEG de fusion.
        val referencePixels = reference.pixels.duplicate().order(ByteOrder.nativeOrder())
        outputBuffer.clear()
        for (y in 0 until height) {
          val rowOffset = y * reference.rowStride
          for (x in 0 until width) {
            outputBuffer.putShort(referencePixels.getShort(rowOffset + x * reference.pixelStride))
          }
        }
        outputBuffer.rewind()
        developAndSaveJpeg(outputBuffer, "SINGLE_RAW", reuseToneParameters = true)
        developAndSaveJpeg(null, "SUPER_RES_RAW", reuseToneParameters = true, superRes = true)
      }
      fusedJpegUri
    } catch (e: Exception) {
      for (uri in savedJpegUris) {
        try {
          if (resolver.delete(uri, null, null) == 0) {
            Log.w(TAG, "Impossible de supprimer la photo JPEG partielle: $uri")
          }
        } catch (cleanupError: Exception) {
          e.addSuppressed(cleanupError)
        }
      }
      throw e
    }

    return mapOf<String, Any>(
      "count" to frames.size,
      "fusionTimeMs" to fusionTimeMs,
      "individualCount" to if (keepIndividualFiles) frames.size else 0,
      "individualFilesKept" to keepIndividualFiles,
      "fusedFileName" to fusedFileName,
      "directory" to "DCIM/MonApp/RAW",
      "jpegUri" to jpegUri.toString(),
      "demosaic" to "rcd"
    )
  }

  private data class ColorCalibration(
    val source: String,
    val gains: FloatArray,
    val matrix: FloatArray
  )

  private fun resolveColorCalibration(result: TotalCaptureResult): ColorCalibration {
    val colorGains = result.get(CaptureResult.COLOR_CORRECTION_GAINS) as? RggbChannelVector
    val colorTransform = result.get(CaptureResult.COLOR_CORRECTION_TRANSFORM) as? ColorSpaceTransform
    if (colorGains != null && colorTransform != null) {
      val gains = floatArrayOf(
        colorGains.red,
        colorGains.greenEven,
        colorGains.greenOdd,
        colorGains.blue
      )
      val matrix = FloatArray(9)
      for (row in 0..2) {
        for (col in 0..2) {
          matrix[row * 3 + col] = colorTransform.getElement(col, row).toFloat()
        }
      }
      return ColorCalibration("color_correction", gains, matrix)
    }

    val neutralPoint = (result.get(CaptureResult.SENSOR_NEUTRAL_COLOR_POINT) as? FloatArray)
      ?: floatArrayOf(1.0f, 1.0f, 1.0f)
    val neutralR = if (neutralPoint.isNotEmpty()) neutralPoint[0] else 1.0f
    val neutralB = if (neutralPoint.size > 2) neutralPoint[2] else 1.0f
    val gains = floatArrayOf(
      1.0f / neutralR.coerceAtLeast(1.0e-3f),
      1.0f,
      1.0f,
      1.0f / neutralB.coerceAtLeast(1.0e-3f)
    )
    val matrix = floatArrayOf(
      3.1338561f, -1.6168667f, -0.4906146f,
      -0.9787684f, 1.9161415f, 0.0334540f,
      0.0719453f, -0.2289914f, 1.4052427f
    )
    return ColorCalibration("dng_fallback", gains, matrix)
  }

  private data class CfaValues(
    val r: Double,
    val gr: Double,
    val gb: Double,
    val b: Double
  )

  private fun computeRawMinMax(rawBuffer: ByteBuffer, width: Int, height: Int): Pair<Int, Int> {
    val raw = rawBuffer.duplicate().order(ByteOrder.nativeOrder())
    raw.position(0)
    var minValue = Int.MAX_VALUE
    var maxValue = Int.MIN_VALUE
    for (y in 0 until height) {
      for (x in 0 until width) {
        val value = raw.getShort((y * width + x) * 2L.toInt()).toInt() and 0xFFFF
        minValue = minOf(minValue, value)
        maxValue = maxOf(maxValue, value)
      }
    }
    return minValue to maxValue
  }

  private fun readBlackLevelPattern(characteristics: CameraCharacteristics): FloatArray {
    val pattern = characteristics.get(CameraCharacteristics.SENSOR_BLACK_LEVEL_PATTERN)
    val blackLevelPattern = pattern as? BlackLevelPattern
    if (blackLevelPattern != null) {
      val values = IntArray(4)
      blackLevelPattern.copyTo(values, 0)
      return values.map { it.toFloat() }.toFloatArray()
    }
    return floatArrayOf(0f, 0f, 0f, 0f)
  }

  private fun readDynamicBlackLevel(result: TotalCaptureResult): FloatArray {
    val dynamicValue = result.get(CaptureResult.SENSOR_DYNAMIC_BLACK_LEVEL)
    return when (dynamicValue) {
      is FloatArray -> {
        val values = FloatArray(4)
        for (index in 0 until minOf(4, dynamicValue.size)) {
          values[index] = dynamicValue[index]
        }
        values
      }
      is IntArray -> {
        val values = FloatArray(4)
        for (index in 0 until minOf(4, dynamicValue.size)) {
          values[index] = dynamicValue[index].toFloat()
        }
        values
      }
      is DoubleArray -> {
        val values = FloatArray(4)
        for (index in 0 until minOf(4, dynamicValue.size)) {
          values[index] = dynamicValue[index].toFloat()
        }
        values
      }
      is RggbChannelVector -> floatArrayOf(
        dynamicValue.red,
        dynamicValue.greenEven,
        dynamicValue.greenOdd,
        dynamicValue.blue
      )
      is Number -> floatArrayOf(
        dynamicValue.toFloat(),
        dynamicValue.toFloat(),
        dynamicValue.toFloat(),
        dynamicValue.toFloat()
      )
      else -> floatArrayOf(0f, 0f, 0f, 0f)
    }
  }

  private fun readSensorInfoWhiteLevel(characteristics: CameraCharacteristics): Float {
    val value = characteristics.get(CameraCharacteristics.SENSOR_INFO_WHITE_LEVEL) ?: 0
    return value.toFloat()
  }

  private fun readDynamicWhiteLevel(result: TotalCaptureResult): Float {
    val value = result.get(CaptureResult.SENSOR_DYNAMIC_WHITE_LEVEL)
    return when (value) {
      is Number -> value.toFloat()
      else -> 0f
    }
  }

  private fun resolveEffectiveBlackLevel(
    rawMinMax: Pair<Int, Int>,
    blackPatternValues: FloatArray,
    dynamicBlackValues: FloatArray,
    cfaPattern: String
  ): Float {
    val sourceBlack = if (dynamicBlackValues.any { it > 0f }) dynamicBlackValues else blackPatternValues
    val blackValue = sourceBlack
      .filter { it >= 0f }
      .average()
      .toFloat()
      .coerceAtLeast(0f)
    return if (blackValue > 0f) blackValue else rawMinMax.first.toFloat().coerceAtLeast(0f)
  }

  private fun resolveEffectiveWhiteLevel(
    rawMinMax: Pair<Int, Int>,
    sensorInfoWhiteLevel: Float,
    dynamicWhiteLevel: Float
  ): Float {
    val infoWhite = sensorInfoWhiteLevel.coerceAtLeast(1f)
    val dynamicWhite = if (dynamicWhiteLevel > 0f) dynamicWhiteLevel else infoWhite
    return dynamicWhite.coerceAtLeast(1f)
  }

  private fun computeCfaRawMeanBeforeBlackSubtraction(
    rawBuffer: ByteBuffer,
    width: Int,
    height: Int,
    cfaPattern: String
  ): CfaValues {
    val raw = rawBuffer.duplicate().order(ByteOrder.nativeOrder())
    raw.position(0)
    var r = 0.0
    var gr = 0.0
    var gb = 0.0
    var b = 0.0
    var rCount = 0
    var grCount = 0
    var gbCount = 0
    var bCount = 0
    for (y in 0 until height) {
      for (x in 0 until width) {
        val value = raw.getShort((y * width + x) * 2L.toInt()).toInt() and 0xFFFF
        when {
          isCfaRed(x, y, cfaPattern) -> {
            r += value.toDouble(); rCount++
          }
          isCfaBlue(x, y, cfaPattern) -> {
            b += value.toDouble(); bCount++
          }
          isCfaGreen(x, y, cfaPattern) -> {
            if (x % 2 == 0) {
              gr += value.toDouble(); grCount++
            } else {
              gb += value.toDouble(); gbCount++
            }
          }
        }
      }
    }
    return CfaValues(
      r = r / rCount.coerceAtLeast(1),
      gr = gr / grCount.coerceAtLeast(1),
      gb = gb / gbCount.coerceAtLeast(1),
      b = b / bCount.coerceAtLeast(1)
    )
  }

  private fun computeCfaMeanBeforeGain(
    rawBuffer: ByteBuffer,
    width: Int,
    height: Int,
    cfaPattern: String,
    blackLevel: Float,
    whiteLevel: Float
  ): CfaValues {
    val raw = rawBuffer.duplicate().order(ByteOrder.nativeOrder())
    raw.position(0)
    var r = 0.0
    var gr = 0.0
    var gb = 0.0
    var b = 0.0
    var rCount = 0
    var grCount = 0
    var gbCount = 0
    var bCount = 0
    for (y in 0 until height) {
      for (x in 0 until width) {
        val value = raw.getShort((y * width + x) * 2L.toInt()).toInt() and 0xFFFF
        val normalized = ((value - blackLevel) / (whiteLevel - blackLevel).coerceAtLeast(1.0f)).coerceIn(0.0f, 1.0f)
        when {
          isCfaRed(x, y, cfaPattern) -> {
            r += normalized.toDouble(); rCount++
          }
          isCfaBlue(x, y, cfaPattern) -> {
            b += normalized.toDouble(); bCount++
          }
          isCfaGreen(x, y, cfaPattern) -> {
            if (x % 2 == 0) {
              gr += normalized.toDouble(); grCount++
            } else {
              gb += normalized.toDouble(); gbCount++
            }
          }
        }
      }
    }
    return CfaValues(
      r = r / rCount.coerceAtLeast(1),
      gr = gr / grCount.coerceAtLeast(1),
      gb = gb / gbCount.coerceAtLeast(1),
      b = b / bCount.coerceAtLeast(1)
    )
  }

  private fun computeCfaMeanAfterGain(
    rawBuffer: ByteBuffer,
    width: Int,
    height: Int,
    cfaPattern: String,
    gains: FloatArray,
    blackLevel: Float,
    whiteLevel: Float
  ): CfaValues {
    val raw = rawBuffer.duplicate().order(ByteOrder.nativeOrder())
    raw.position(0)
    var r = 0.0
    var gr = 0.0
    var gb = 0.0
    var b = 0.0
    var rCount = 0
    var grCount = 0
    var gbCount = 0
    var bCount = 0
    for (y in 0 until height) {
      for (x in 0 until width) {
        val value = raw.getShort((y * width + x) * 2L.toInt()).toInt() and 0xFFFF
        val normalized = ((value - blackLevel) / (whiteLevel - blackLevel).coerceAtLeast(1.0f)).coerceIn(0.0f, 1.0f)
        val gainR = gains[0]
        val gainGe = gains[1]
        val gainGo = gains[2]
        val gainB = gains[3]
        val greenGain = if (((x + y) % 2) == 0) gainGe else gainGo
        val channelValue = when {
          isCfaRed(x, y, cfaPattern) -> (normalized * gainR).coerceIn(0.0f, 1.0f)
          isCfaBlue(x, y, cfaPattern) -> (normalized * gainB).coerceIn(0.0f, 1.0f)
          isCfaGreen(x, y, cfaPattern) -> (normalized * greenGain).coerceIn(0.0f, 1.0f)
          else -> 0.0f
        }
        when {
          isCfaRed(x, y, cfaPattern) -> {
            r += channelValue.toDouble(); rCount++
          }
          isCfaBlue(x, y, cfaPattern) -> {
            b += channelValue.toDouble(); bCount++
          }
          isCfaGreen(x, y, cfaPattern) -> {
            if (x % 2 == 0) {
              gr += channelValue.toDouble(); grCount++
            } else {
              gb += channelValue.toDouble(); gbCount++
            }
          }
        }
      }
    }
    return CfaValues(
      r = r / rCount.coerceAtLeast(1),
      gr = gr / grCount.coerceAtLeast(1),
      gb = gb / gbCount.coerceAtLeast(1),
      b = b / bCount.coerceAtLeast(1)
    )
  }

  private fun computeBlackLevel(rawBuffer: ByteBuffer, width: Int, height: Int): Float {
    val raw = rawBuffer.duplicate().order(ByteOrder.nativeOrder())
    raw.position(0)
    var black = Float.MAX_VALUE
    for (y in 0 until height) {
      for (x in 0 until width) {
        val value = raw.getShort((y * width + x) * 2L.toInt()).toInt() and 0xFFFF
        black = minOf(black, value.toFloat())
      }
    }
    return black * 0.25f
  }

  private fun computeWhiteLevel(rawBuffer: ByteBuffer, width: Int, height: Int): Float {
    val raw = rawBuffer.duplicate().order(ByteOrder.nativeOrder())
    raw.position(0)
    var white = 0f
    for (y in 0 until height) {
      for (x in 0 until width) {
        val value = raw.getShort((y * width + x) * 2L.toInt()).toInt() and 0xFFFF
        white = maxOf(white, value.toFloat())
      }
    }
    return white
  }

  private fun isCfaRed(x: Int, y: Int, cfaPattern: String): Boolean {
    return when (cfaPattern) {
      "RGGB" -> (x % 2 == 0) && (y % 2 == 0)
      "BGGR" -> (x % 2 == 1) && (y % 2 == 1)
      "GRBG" -> (x % 2 == 1) && (y % 2 == 0)
      "GBRG" -> (x % 2 == 0) && (y % 2 == 1)
      else -> (x % 2 == 0) && (y % 2 == 0)
    }
  }

  private fun isCfaBlue(x: Int, y: Int, cfaPattern: String): Boolean {
    return when (cfaPattern) {
      "RGGB" -> (x % 2 == 1) && (y % 2 == 1)
      "BGGR" -> (x % 2 == 0) && (y % 2 == 0)
      "GRBG" -> (x % 2 == 0) && (y % 2 == 1)
      "GBRG" -> (x % 2 == 1) && (y % 2 == 0)
      else -> (x % 2 == 1) && (y % 2 == 1)
    }
  }

  private fun isCfaGreen(x: Int, y: Int, cfaPattern: String): Boolean {
    return !isCfaRed(x, y, cfaPattern) && !isCfaBlue(x, y, cfaPattern)
  }

  private fun describeCfaPattern(cfaPattern: String): String {
    return when (cfaPattern) {
      "RGGB" -> "RGGB: R(x even,y even), G(x odd,y even|x even,y odd), B(x odd,y odd)"
      "BGGR" -> "BGGR: B(x even,y even), G(x odd,y even|x even,y odd), R(x odd,y odd)"
      "GRBG" -> "GRBG: G(x even,y even), R(x odd,y even), B(x even,y odd), G(x odd,y odd)"
      "GBRG" -> "GBRG: G(x even,y even), B(x odd,y even), R(x even,y odd), G(x odd,y odd)"
      else -> cfaPattern
    }
  }

  private fun cfaChannelIndex(x: Int, y: Int, cfaPattern: String): Int {
    return when {
      isCfaRed(x, y, cfaPattern) -> 0
      isCfaBlue(x, y, cfaPattern) -> 2
      else -> 1
    }
  }

  private fun sampleRawAt(rawBuffer: ByteBuffer, width: Int, height: Int, x: Int, y: Int): Int {
    if (x < 0 || x >= width || y < 0 || y >= height) return 0
    return rawBuffer.getShort((y * width + x) * 2L.toInt()).toInt() and 0xFFFF
  }

  private fun sensorExifOrientation(characteristics: CameraCharacteristics): Int {
    return when (characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 0) {
      0 -> ExifInterface.ORIENTATION_NORMAL
      90 -> ExifInterface.ORIENTATION_ROTATE_90
      180 -> ExifInterface.ORIENTATION_ROTATE_180
      270 -> ExifInterface.ORIENTATION_ROTATE_270
      else -> throw IllegalArgumentException("Orientation capteur invalide")
    }
  }

  private fun rgbaMean(rgbaBytes: ByteArray): Triple<Double, Double, Double> {
    if (rgbaBytes.isEmpty()) return Triple(0.0, 0.0, 0.0)
    var r = 0.0
    var g = 0.0
    var b = 0.0
    var count = 0
    var index = 0
    while (index < rgbaBytes.size) {
      r += (rgbaBytes[index].toInt() and 0xFF).toDouble()
      g += (rgbaBytes[index + 1].toInt() and 0xFF).toDouble()
      b += (rgbaBytes[index + 2].toInt() and 0xFF).toDouble()
      index += 4
      count += 1
    }
    val pixelCount = count.coerceAtLeast(1)
    return Triple(r / pixelCount, g / pixelCount, b / pixelCount)
  }

  private fun bitmapToJpegWithOrientation(bitmap: Bitmap, orientation: Int): ByteArray {
    val matrix = android.graphics.Matrix()
    when (orientation) {
      ExifInterface.ORIENTATION_ROTATE_90 -> matrix.postRotate(90f)
      ExifInterface.ORIENTATION_ROTATE_180 -> matrix.postRotate(180f)
      ExifInterface.ORIENTATION_ROTATE_270 -> matrix.postRotate(270f)
      ExifInterface.ORIENTATION_FLIP_HORIZONTAL -> matrix.postScale(-1f, 1f)
      ExifInterface.ORIENTATION_FLIP_VERTICAL -> matrix.postScale(1f, -1f)
      ExifInterface.ORIENTATION_TRANSPOSE -> {
        matrix.postScale(-1f, 1f)
        matrix.postRotate(90f)
      }
      ExifInterface.ORIENTATION_TRANSVERSE -> {
        matrix.postScale(-1f, 1f)
        matrix.postRotate(270f)
      }
      else -> Unit
    }

    val rotated = if (matrix.isIdentity) bitmap else Bitmap.createBitmap(
      bitmap,
      0,
      0,
      bitmap.width,
      bitmap.height,
      matrix,
      true
    )

    return try {
      val output = ByteArrayOutputStream()
      check(rotated.compress(Bitmap.CompressFormat.JPEG, 95, output)) { "La compression JPEG a échoué" }
      output.toByteArray()
    } finally {
      if (rotated !== bitmap) rotated.recycle()
    }
  }

  private fun saveDevelopedJpegToMediaStore(
    context: Context,
    jpegBytes: ByteArray,
    fileName: String
  ): Uri {
    val values = ContentValues().apply {
      put(MediaStore.MediaColumns.DISPLAY_NAME, fileName)
      put(MediaStore.MediaColumns.MIME_TYPE, "image/jpeg")
      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
        put(MediaStore.MediaColumns.RELATIVE_PATH, "DCIM/MonApp")
        put(MediaStore.MediaColumns.IS_PENDING, 1)
      } else {
        val legacyDirectory = File(
          Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DCIM),
          "MonApp"
        )
        if (!legacyDirectory.mkdirs() && !legacyDirectory.isDirectory) {
          throw IllegalStateException("Impossible de créer l'album DCIM/MonApp")
        }
        put(MediaStore.MediaColumns.DATA, File(legacyDirectory, fileName).absolutePath)
      }
    }

    val resolver = context.contentResolver
    val uri = resolver.insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, values)
      ?: throw IllegalStateException("MediaStore n'a pas créé l'entrée JPEG pour $fileName")

    try {
      resolver.openOutputStream(uri)?.use { output -> output.write(jpegBytes) }
        ?: throw IllegalStateException("Impossible d'ouvrir la destination JPEG pour $fileName (uri=${uri})")

      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
        val published = ContentValues().apply { put(MediaStore.MediaColumns.IS_PENDING, 0) }
        if (resolver.update(uri, published, null, null) == 0) {
          throw IllegalStateException("Impossible de publier la photo JPEG dans l'album MonApp: ${uri}")
        }
      }

      val fileDescriptor = resolver.openFileDescriptor(uri, "rw")
        ?: throw IllegalStateException("Impossible d'ouvrir le FileDescriptor rw pour ${uri}")
      try {
        val exif = ExifInterface(fileDescriptor.fileDescriptor)
        exif.setAttribute(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL.toString())
        exif.saveAttributes()
      } finally {
        fileDescriptor.close()
      }

      return uri
    } catch (e: Exception) {
      Log.e("DEVELOP", "etape exif_write uri=${uri}", e)
      if (resolver.delete(uri, null, null) == 0) {
        Log.w(TAG, "Impossible de supprimer la photo JPEG partielle: $uri")
      }
      throw e
    }
  }

  private fun writeDngToMediaStore(
    context: Context,
    legacyDirectory: File,
    fileName: String,
    insertedUris: MutableList<Uri>,
    writeDng: (OutputStream) -> Unit
  ) {
    val values = ContentValues().apply {
      put(MediaStore.MediaColumns.DISPLAY_NAME, fileName)
      put(MediaStore.MediaColumns.MIME_TYPE, "image/x-adobe-dng")
      if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
        put(MediaStore.MediaColumns.RELATIVE_PATH, "DCIM/MonApp/RAW")
        put(MediaStore.MediaColumns.IS_PENDING, 1)
      } else {
        put(MediaStore.MediaColumns.DATA, File(legacyDirectory, fileName).absolutePath)
      }
    }
    val resolver = context.contentResolver
    val uri = resolver.insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, values)
      ?: throw IllegalStateException("MediaStore n'a pas créé l'entrée pour $fileName")
    insertedUris.add(uri)

    val output = resolver.openOutputStream(uri)
      ?: throw IllegalStateException("Impossible d'ouvrir le DNG de destination $fileName")
    output.use(writeDng)
  }

  private fun publishRawFiles(context: Context, uris: List<Uri>) {
    if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return

    val publishedValues = ContentValues().apply {
      put(MediaStore.MediaColumns.IS_PENDING, 0)
    }
    uris.forEach { uri ->
      if (context.contentResolver.update(uri, publishedValues, null, null) == 0) {
        throw IllegalStateException("Impossible de publier une image RAW dans la galerie")
      }
    }
  }

}
