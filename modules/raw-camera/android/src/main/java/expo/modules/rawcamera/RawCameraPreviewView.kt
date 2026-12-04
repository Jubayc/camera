package expo.modules.rawcamera

import android.content.Context
import android.graphics.Matrix
import android.graphics.SurfaceTexture
import android.util.Log
import android.view.Surface
import android.view.TextureView
import android.view.WindowManager
import expo.modules.kotlin.AppContext
import expo.modules.kotlin.views.ExpoView
import kotlin.math.min

class RawCameraPreviewView(
  context: Context,
  appContext: AppContext
) : ExpoView(context, appContext), TextureView.SurfaceTextureListener {
  private val textureView = TextureView(context).apply {
    surfaceTextureListener = this@RawCameraPreviewView
    layoutParams = LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT)
  }

  private var previewSurface: Surface? = null
  private var previewBufferWidth = 0
  private var previewBufferHeight = 0
  private var sensorOrientation = 0
  private var frontFacing = false

  var onPreviewSurfaceChanged: ((Surface?) -> Unit)? = null
    set(value) {
      field = value
      value?.invoke(previewSurface)
    }

  init {
    addView(textureView)
  }

  fun configurePreview(width: Int, height: Int, orientation: Int, isFrontFacing: Boolean) {
    previewBufferWidth = width
    previewBufferHeight = height
    sensorOrientation = orientation
    frontFacing = isFrontFacing
    textureView.surfaceTexture?.setDefaultBufferSize(width, height)
    applyPreviewTransform()
  }

  override fun onSizeChanged(width: Int, height: Int, oldWidth: Int, oldHeight: Int) {
    super.onSizeChanged(width, height, oldWidth, oldHeight)
    applyPreviewTransform()
  }

  override fun onSurfaceTextureAvailable(surfaceTexture: SurfaceTexture, width: Int, height: Int) {
    previewSurface?.release()
    previewSurface = Surface(surfaceTexture)
    onPreviewSurfaceChanged?.invoke(previewSurface)
    applyPreviewTransform()
  }

  override fun onSurfaceTextureSizeChanged(surface: SurfaceTexture, width: Int, height: Int) {
    applyPreviewTransform()
  }

  override fun onSurfaceTextureDestroyed(surfaceTexture: SurfaceTexture): Boolean {
    onPreviewSurfaceChanged?.invoke(null)
    previewSurface?.release()
    previewSurface = null
    return true
  }

  override fun onSurfaceTextureUpdated(surface: SurfaceTexture) = Unit

  private fun applyPreviewTransform() {
    if (width == 0 || height == 0 || previewBufferWidth == 0 || previewBufferHeight == 0) return

    val displayRotation = (context.getSystemService(Context.WINDOW_SERVICE) as WindowManager)
      .defaultDisplay.rotation
    val displayDegrees = when (displayRotation) {
      Surface.ROTATION_90 -> 90
      Surface.ROTATION_180 -> 180
      Surface.ROTATION_270 -> 270
      else -> 0
    }

    val sensorDegrees = sensorOrientation % 360
    val manualRotationDegrees = 0f

    val rotatedWidth = previewBufferWidth.toFloat()
    val rotatedHeight = previewBufferHeight.toFloat()
    val scale = min(width.toFloat() / rotatedWidth, height.toFloat() / rotatedHeight)
    val offsetX = (width.toFloat() - rotatedWidth * scale) / 2f
    val offsetY = (height.toFloat() - rotatedHeight * scale) / 2f

    val transform = Matrix()
    val centerX = rotatedWidth / 2f
    val centerY = rotatedHeight / 2f
    if (manualRotationDegrees != 0f) {
      transform.setRotate(manualRotationDegrees, centerX, centerY)
    } else {
      transform.reset()
    }
    if (frontFacing) {
      transform.postScale(-1f, 1f, centerX, centerY)
    }
    transform.postScale(scale, scale, centerX, centerY)
    transform.postTranslate(offsetX, offsetY)

    Log.d(
      "RawCameraPreview",
      "setTransform sensorOrientation=$sensorDegrees displayRotation=$displayDegrees view=${width}x${height} buffer=${previewBufferWidth}x${previewBufferHeight} finalRotation=${manualRotationDegrees} scale=$scale"
    )
    textureView.setTransform(transform)
  }

  fun releasePreviewSurface() {
    previewSurface?.release()
    previewSurface = null
    textureView.surfaceTextureListener = null
  }
}
