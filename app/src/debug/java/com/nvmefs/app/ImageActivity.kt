package com.nvmefs.app

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.os.Bundle
import java.io.File

/** Shows a disk image as if it were a connected hard disk. Changes stay in memory. */
class ImageActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        DriveImage.attach(this, intent.getStringExtra("image")!!)
        startActivity(Intent(this, MainActivity::class.java))
        finish()
    }
}

object DriveImage {
    init { System.loadLibrary("nvmefs") }

    fun attach(c: Context, name: String) {
        DriveManager.init(c)
        DriveManager.attachImage(name) { open(File(c.filesDir, name).path.toByteArray()) }
    }
    private external fun open(path: ByteArray): Int
}
