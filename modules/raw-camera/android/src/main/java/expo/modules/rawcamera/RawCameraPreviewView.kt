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
import kotlin.math.max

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
    val viewWidth = textureView.width.toFloat()
    val viewHeight = textureView.height.toFloat()
    if (viewWidth == 0f || viewHeight == 0f || previewBufferWidth == 0 || previewBufferHeight == 0) return

    val displayRotation = (context.getSystemService(Context.WINDOW_SERVICE) as WindowManager)
      .defaultDisplay.rotation
    val displayDegrees = when (displayRotation) {
      Surface.ROTATION_90 -> 90
      Surface.ROTATION_180 -> 180
      Surface.ROTATION_270 -> 270
      else -> 0
    }

    val sensorDegrees = sensorOrientation % 360
    // TextureView already applies sensor orientation to the Camera2 buffer.
    val swapAxes = sensorDegrees == 90 || sensorDegrees == 270
    val orientedWidth = (if (swapAxes) previewBufferHeight else previewBufferWidth).toFloat()
    val orientedHeight = (if (swapAxes) previewBufferWidth else previewBufferHeight).toFloat()
    val scale = max(viewWidth / orientedWidth, viewHeight / orientedHeight)

    // The texture already spans the view. Map that rectangle to the centered crop.
    val scaleX = orientedWidth * scale / viewWidth * (if (frontFacing) -1f else 1f)
    val scaleY = orientedHeight * scale / viewHeight
    val translationX = (viewWidth - viewWidth * scaleX) / 2f
    val translationY = (viewHeight - viewHeight * scaleY) / 2f
    val transform = Matrix().apply {
      setScale(scaleX, scaleY)
      postTranslate(translationX, translationY)
    }

    Log.d(
      "RawCameraPreview",
      "setTransform sensorOrientation=$sensorDegrees displayRotation=$displayDegrees " +
        "view=${viewWidth.toInt()}x${viewHeight.toInt()} buffer=${previewBufferWidth}x${previewBufferHeight} " +
        "oriented=${orientedWidth.toInt()}x${orientedHeight.toInt()} finalRotation=0 scale=$scale " +
        "scaleX=$scaleX scaleY=$scaleY translationX=$translationX translationY=$translationY"
    )
    textureView.setTransform(transform)
  }

  fun releasePreviewSurface() {
    previewSurface?.release()
    previewSurface = null
    textureView.surfaceTextureListener = null
  }
}
