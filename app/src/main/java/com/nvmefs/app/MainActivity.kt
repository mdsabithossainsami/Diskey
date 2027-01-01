package com.nvmefs.app

import android.Manifest
import android.app.KeyguardManager
import android.hardware.biometrics.BiometricManager
import android.hardware.biometrics.BiometricPrompt
import android.os.Build
import android.os.Bundle
import android.os.CancellationSignal
import android.os.SystemClock
import androidx.activity.ComponentActivity
import androidx.activity.SystemBarStyle
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.activity.viewModels
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInHorizontally
import androidx.compose.animation.slideOutHorizontally
import androidx.compose.animation.togetherWith
import androidx.compose.foundation.clickable
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveableStateHolder
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.DialogProperties
import androidx.compose.ui.window.SecureFlagPolicy
import kotlinx.coroutines.launch

/** Hides the app behind the phone's own screen lock, if the user wants that. */
class MainActivity : ComponentActivity() {
    private val vm: MainViewModel by viewModels()
    private var leftAt = 0L
    private var asking = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (Build.VERSION.SDK_INT >= 31) window.setHideOverlayWindows(true)  // nothing drawn over a password
        setContent {
            val dark = when (vm.look) { Look.System -> isSystemInDarkTheme(); Look.Dark -> true; Look.Light -> false }
            LaunchedEffect(dark) {
                val style = SystemBarStyle.auto(android.graphics.Color.TRANSPARENT, android.graphics.Color.TRANSPARENT) { dark }
                enableEdgeToEdge(style, style)
            }
            LaunchedEffect(vm.lock) { if (Build.VERSION.SDK_INT >= 33) setRecentsScreenshotEnabled(!vm.lock) }
            // Kept while locked, so that text typed into the editor isn't lost
            val kept = rememberSaveableStateHolder()
            AppTheme(dark) { Surface(Modifier.fillMaxSize()) { if (vm.locked) Locked(::authenticate) else kept.SaveableStateProvider("app") { App(vm) } } }
        }
    }

    override fun onStart() {
        super.onStart()
        if (leftAt != 0L && SystemClock.elapsedRealtime() - leftAt > 60_000) vm.hide()
        if (vm.locked) authenticate()
    }
    override fun onPause() { super.onPause(); leftAt = SystemClock.elapsedRealtime() }
    override fun onResume() { super.onResume(); vm.checkPhone() }

    private fun authenticate() {
        if (asking) return
        if (!getSystemService(KeyguardManager::class.java).isDeviceSecure) return vm.reveal()  // the phone's lock was removed
        val prompt = BiometricPrompt.Builder(this).setTitle("Unlock Diskey")
        if (Build.VERSION.SDK_INT >= 30) prompt.setAllowedAuthenticators(BiometricManager.Authenticators.BIOMETRIC_WEAK or BiometricManager.Authenticators.DEVICE_CREDENTIAL)
        else @Suppress("DEPRECATION") prompt.setDeviceCredentialAllowed(true)
        asking = true
        prompt.build().authenticate(CancellationSignal(), mainExecutor, object : BiometricPrompt.AuthenticationCallback() {
            override fun onAuthenticationSucceeded(result: BiometricPrompt.AuthenticationResult) { asking = false; vm.reveal() }
            override fun onAuthenticationError(code: Int, text: CharSequence) { asking = false }
        })
    }
}

@Composable
private fun Locked(unlock: () -> Unit) = Column(Modifier.fillMaxSize(), Arrangement.spacedBy(20.dp, Alignment.CenterVertically), Alignment.CenterHorizontally) {
    Badge(R.drawable.ic_lock, MaterialTheme.colorScheme.primary, 88.dp)
    Text("Diskey is locked", style = MaterialTheme.typography.titleLarge)
    Button(unlock) { Text("Unlock") }
}

@Composable
private fun App(vm: MainViewModel) {
    Screens(vm)
    vm.unlock?.let { UnlockDialog(vm, it) }
    vm.progress?.let { ProgressDialog(vm, it) }
}

@Composable
internal fun Screens(vm: MainViewModel) {
    val state by DriveManager.state.collectAsState()
    val snackbar = remember { SnackbarHostState() }
    LaunchedEffect(vm.message) { vm.message?.let { vm.message = null; snackbar.showSnackbar(it, duration = SnackbarDuration.Long) } }
    if (Build.VERSION.SDK_INT >= 33) {
        val ask = rememberLauncherForActivityResult(ActivityResultContracts.RequestPermission()) {}
        LaunchedEffect(state.volumes.isNotEmpty()) { if (state.volumes.isNotEmpty()) ask.launch(Manifest.permission.POST_NOTIFICATIONS) }
    }
    val phone by Phone.state.collectAsState()
    val screen = vm.editor?.let { Screen.Edit(it) } ?: vm.details?.let { Screen.Info(it) } ?: vm.browser?.let { Screen.Files(it) } ?: vm.found?.let { Screen.Search(it) } ?: Screen.Home(state, phone)
    AnimatedContent(screen, contentKey = { it.level }, transitionSpec = { slide(targetState.level > initialState.level) }, label = "screen") {
        when (it) {
            is Screen.Edit -> EditorScreen(vm, it.editor, snackbar)
            is Screen.Files -> BrowserScreen(vm, it.browser, snackbar)
            is Screen.Info -> DetailsScreen(vm, it.details)
            is Screen.Search -> FoundScreen(vm, it.found, snackbar)
            is Screen.Home -> MainScreen(vm, it.state, it.phone, snackbar)
        }
    }
}

private sealed class Screen(val level: Int) {
    data class Home(val state: DriveState, val phone: Phone.State) : Screen(0)
    data class Search(val found: Found) : Screen(1)
    data class Files(val browser: Browser) : Screen(2)
    data class Edit(val editor: Editor) : Screen(3)
    data class Info(val details: Details) : Screen(4)
}

/** Deeper screens come in from the right, and leave the same way. */
internal fun slide(deeper: Boolean) = (slideInHorizontally(tween(220)) { if (deeper) it / 5 else -it / 5 } + fadeIn(tween(180)))
    .togetherWith(slideOutHorizontally(tween(220)) { if (deeper) -it / 5 else it / 5 } + fadeOut(tween(120)))

@Composable
private fun UnlockDialog(vm: MainViewModel, u: Unlock) {
    val hasPassword = u.protectors.any { it.type == Protector.PASSWORD }
    val recovery = u.protectors.filter { it.type == Protector.RECOVERY }
    var useRecovery by remember { mutableStateOf(!hasPassword) }
    var secret by remember { mutableStateOf("") }
    var visible by remember { mutableStateOf(false) }
    var readOnly by remember { mutableStateOf(false) }
    AlertDialog(
        onDismissRequest = vm::cancelUnlock,
        properties = DialogProperties(securePolicy = SecureFlagPolicy.SecureOn),  // not in screenshots, recordings or the recent apps
        title = { Text("Unlock BitLocker") },
        text = {
            Column(Modifier.verticalScroll(rememberScrollState()), verticalArrangement = Arrangement.spacedBy(12.dp)) {
                if (!hasPassword && recovery.isEmpty()) Text("This drive can only be unlocked by the PC it came from. Add a password or recovery key to it in Windows first.")
                else {
                    if (hasPassword && recovery.isNotEmpty()) Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        FilterChip(!useRecovery, { useRecovery = false; secret = "" }, { Text("Password") })
                        FilterChip(useRecovery, { useRecovery = true; secret = "" }, { Text("Recovery key") })
                    }
                    OutlinedTextField(
                        value = if (useRecovery) secret.chunked(6).joinToString("-") else secret,
                        onValueChange = { t -> secret = if (useRecovery) t.filter { it in '0'..'9' }.take(48) else t },
                        label = { Text(if (useRecovery) "48-digit recovery key" else "Password") },
                        supportingText = { Text(u.error ?: if (useRecovery) "${secret.length} of 48 digits" else "") },
                        isError = u.error != null, enabled = !u.busy, singleLine = !useRecovery,
                        visualTransformation = if (useRecovery || visible) VisualTransformation.None else PasswordVisualTransformation(),
                        keyboardOptions = KeyboardOptions(autoCorrectEnabled = false, keyboardType = if (useRecovery) KeyboardType.Number else KeyboardType.Password),
                        modifier = Modifier.fillMaxWidth(),
                    )
                    if (!useRecovery) Toggle("Show password", visible) { visible = it }
                    else for (r in recovery) Text("Key ID: ${r.keyId}\nFind it at account.microsoft.com/devices/recoverykey", style = MaterialTheme.typography.bodySmall)
                    Toggle("Open read-only", readOnly) { readOnly = it }
                    if (u.busy) LinearProgressIndicator(Modifier.fillMaxWidth())
                }
            }
        },
        confirmButton = {
            TextButton({ vm.submitUnlock(secret, useRecovery, readOnly) }, enabled = !u.busy && if (useRecovery) secret.length == 48 else secret.isNotEmpty()) { Text("Unlock") }
        },
        dismissButton = { TextButton(vm::cancelUnlock, enabled = !u.busy) { Text("Cancel") } },
    )
}

@Composable
private fun Toggle(label: String, on: Boolean, change: (Boolean) -> Unit) = Row(
    Modifier.fillMaxWidth().clickable { change(!on) }, verticalAlignment = Alignment.CenterVertically) {
    Checkbox(on, change); Text(label)
}

@Composable
private fun ProgressDialog(vm: MainViewModel, p: Progress) = AlertDialog(
    onDismissRequest = {},
    title = { Text(p.title) },
    text = {
        Column(verticalArrangement = Arrangement.spacedBy(12.dp)) {
            if (p.item.isNotEmpty()) Text(p.item, maxLines = 1, overflow = TextOverflow.MiddleEllipsis)
            if (p.total > 0) {
                LinearProgressIndicator({ (p.done.toFloat() / p.total).coerceIn(0f, 1f) }, Modifier.fillMaxWidth())
                val left = if (p.perSecond > 0) (p.total - p.done).coerceAtLeast(0) / p.perSecond else -1
                Text("${sizeText(p.done)} of ${sizeText(p.total)}" + if (p.perSecond > 0) " · ${sizeText(p.perSecond)}/s" else "", style = MaterialTheme.typography.bodySmall)
                if (left > 0) Text(if (left < 60) "About $left s left" else "About ${(left + 59) / 60} min left", style = MaterialTheme.typography.bodySmall)
            } else LinearProgressIndicator(Modifier.fillMaxWidth())
        }
    },
    confirmButton = { if (p.item.isNotEmpty()) TextButton(vm::cancelJob) { Text("Cancel") } },
)
