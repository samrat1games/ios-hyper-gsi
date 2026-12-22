package com.ioshyper.gsi

import android.app.Application
import com.google.android.material.color.DynamicColors

class App : Application() {
    override fun onCreate() {
        super.onCreate()
        // Material You dynamic wallpaper color palette on Android 12+
        DynamicColors.applyToActivitiesIfAvailable(this)
    }
}
