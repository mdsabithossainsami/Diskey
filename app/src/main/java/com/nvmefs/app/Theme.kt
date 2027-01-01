package com.nvmefs.app

import androidx.annotation.DrawableRes
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.*
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.compositeOver
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp

internal val Dark = darkColorScheme(
    primary = Color(0xFF8B90FF), onPrimary = Color(0xFF0D0F1E), primaryContainer = Color(0xFF2C3180), onPrimaryContainer = Color(0xFFE3E4FF),
    secondary = Color(0xFFF2B84B), onSecondary = Color(0xFF2C1C00), secondaryContainer = Color(0xFF2C3180), onSecondaryContainer = Color(0xFFE3E4FF),
    background = Color(0xFF0D0F1E), onBackground = Color(0xFFF2F3FA), surface = Color(0xFF0D0F1E), onSurface = Color(0xFFF2F3FA),
    surfaceVariant = Color(0xFF181C2E), onSurfaceVariant = Color(0xFF9FA4C2), outline = Color(0xFF5C6284), outlineVariant = Color(0xFF2B3049),
    surfaceContainerLowest = Color(0xFF0A0C18), surfaceContainerLow = Color(0xFF181C2E), surfaceContainer = Color(0xFF1B2034),
    surfaceContainerHigh = Color(0xFF20253B), surfaceContainerHighest = Color(0xFF181C2E),
    error = Color(0xFFFF8A85), errorContainer = Color(0xFF4A1D24), onErrorContainer = Color(0xFFFFDAD8))
internal val Light = lightColorScheme(
    primary = Color(0xFF4A4FE0), onPrimary = Color.White, primaryContainer = Color(0xFFDFE0FF), onPrimaryContainer = Color(0xFF14175C),
    secondary = Color(0xFF9A6200), onSecondary = Color.White, secondaryContainer = Color(0xFFDFE0FF), onSecondaryContainer = Color(0xFF14175C),
    background = Color(0xFFEEF0FA), onBackground = Color(0xFF14172B), surface = Color(0xFFEEF0FA), onSurface = Color(0xFF14172B),
    surfaceVariant = Color.White, onSurfaceVariant = Color(0xFF565B7C), outline = Color(0xFF8388A8), outlineVariant = Color(0xFFD3D7EA),
    surfaceContainerLowest = Color.White, surfaceContainerLow = Color.White, surfaceContainer = Color.White,
    surfaceContainerHigh = Color.White, surfaceContainerHighest = Color.White)

/** The two large tiles look the same in both themes, with white text on them. */
internal val Indigo = Color(0xFF565CF0)
internal val Forest = Color(0xFF07683F)
private val Ember = Color(0xFFF08A4B)

@Composable
internal fun AppTheme(dark: Boolean, content: @Composable () -> Unit) = MaterialTheme(if (dark) Dark else Light, content = content)

// A fixed colour per Kind, checked for colour blindness in this order on both backgrounds
private val KindLight = listOf(0xFF257DE0, 0xFFF47230, 0xFF00B894, 0xFFF2A600, 0xFFEE7FAC, 0xFF008A17, 0xFF6A4CE2).map { Color(it) }
private val KindDark = listOf(0xFF338CED, 0xFFE76624, 0xFF00A888, 0xFFD28E05, 0xFFE24D8B, 0xFF0AAC23, 0xFF9887EF).map { Color(it) }

@Composable
internal fun kindColors() = if (MaterialTheme.colorScheme.background.luminance() < .5f) KindDark else KindLight

@DrawableRes
internal fun kindIcon(k: Kind) = when (k) {
    Kind.Video -> R.drawable.ic_video
    Kind.Image -> R.drawable.ic_image
    Kind.Audio -> R.drawable.ic_music
    Kind.Document -> R.drawable.ic_document
    Kind.App -> R.drawable.ic_app
    Kind.Archive -> R.drawable.ic_archive
    Kind.Other -> R.drawable.ic_file
}

/** Shares of a whole, each with its colour, drawn clockwise from the top. */
internal data class Slice(val part: Float, val color: Color)

/** A full ring: the slices, and the track for what is left. */
@Composable
internal fun SliceRing(slices: List<Slice>, size: Dp, stroke: Dp, content: @Composable BoxScope.() -> Unit) = Box(Modifier.size(size), Alignment.Center) {
    val track = MaterialTheme.colorScheme.outlineVariant
    Canvas(Modifier.fillMaxSize()) {
        val w = stroke.toPx()
        val box = Size(this.size.width - w, this.size.height - w)
        val gap = if (slices.size > 1) 2.dp.toPx() / (Math.PI.toFloat() * box.width) * 360 else 0f
        drawArc(track, 0f, 360f, false, Offset(w / 2, w / 2), box, style = Stroke(w))
        var at = -90f
        for (s in slices) {
            val sweep = s.part * 360
            if (sweep > gap) drawArc(s.color, at, sweep - gap, false, Offset(w / 2, w / 2), box, style = Stroke(w))
            at += sweep
        }
    }
    content()
}

/** How full something is, from indigo to orange. */
@Composable
internal fun UsedRing(used: Float, size: Dp, stroke: Dp, content: @Composable BoxScope.() -> Unit) = Box(Modifier.size(size), Alignment.Center) {
    val track = MaterialTheme.colorScheme.outlineVariant
    Canvas(Modifier.fillMaxSize()) {
        val w = stroke.toPx()
        val box = Size(this.size.width - w, this.size.height - w)
        drawArc(track, 0f, 360f, false, Offset(w / 2, w / 2), box, style = Stroke(w))
        if (used > 0) drawArc(Brush.verticalGradient(listOf(Indigo, Color(0xFF9A6BC0), Ember)), -90f, 360 * used.coerceAtMost(1f), false,
            Offset(w / 2, w / 2), box, style = Stroke(w, cap = StrokeCap.Round))
    }
    content()
}

/** An icon on a tinted square, the same everywhere a file or folder is shown. */
@Composable
internal fun Badge(@DrawableRes icon: Int, color: Color, size: Dp = 44.dp, faded: Boolean = false) =
    Box(Modifier.size(size).clip(RoundedCornerShape(size * .3f)).background(color.copy(alpha = if (faded) .08f else .17f)), Alignment.Center) {
        Icon(painterResource(icon), null, Modifier.size(size * .52f), tint = color.copy(alpha = if (faded) .5f else 1f))
    }

/** A small upright gauge at the start of a card. */
@Composable
internal fun Meter(part: Float, color: Color, height: Dp = 44.dp) =
    Box(Modifier.size(5.dp, height).clip(RoundedCornerShape(3.dp)).background(color.copy(alpha = .3f)), Alignment.BottomCenter) {
        Box(Modifier.fillMaxWidth().fillMaxHeight(part.coerceIn(0f, 1f)).background(color))
    }

@Composable
internal fun tinted(color: Color) = color.copy(alpha = .13f).compositeOver(MaterialTheme.colorScheme.surfaceContainerLow)
