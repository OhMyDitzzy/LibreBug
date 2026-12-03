/*
 * Copyright (C) 2026 OhMyDitzzy & LibreBug contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of LibreBug.
 *
 * LibreBug is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * LibreBug is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with LibreBug. If not, see <https://www.gnu.org/licenses/>.
 */

package com.ditzzy.librebug.ui.theme

import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color

private val LightColors = lightColorScheme(
    primary = Ocean, onPrimary = Color.White,
    primaryContainer = OceanMist, onPrimaryContainer = OceanInk,
    secondary = Color(0xFF49616F), onSecondary = Color.White,
    secondaryContainer = Color(0xFFD0E6F4), onSecondaryContainer = Color(0xFF102E3B),
    tertiary = Color(0xFF006B60), onTertiary = Color.White,
    tertiaryContainer = Color(0xFF9EF2E1), onTertiaryContainer = Color(0xFF00201B),
    background = Color(0xFFF4F9FD), onBackground = Color(0xFF14232C),
    surface = Color(0xFFFAFCFF), onSurface = Color(0xFF14232C),
    surfaceVariant = Color(0xFFDEE8EF), onSurfaceVariant = Color(0xFF40515D),
    surfaceContainerLowest = Color.White, surfaceContainerLow = Color(0xFFEDF4F9),
    surfaceContainer = Color(0xFFE7F0F6), surfaceContainerHigh = Color(0xFFE1ECF3),
    surfaceContainerHighest = Color(0xFFDAE6EE),
    outline = Color(0xFF70818D), outlineVariant = Color(0xFFBECDD7),
)

private val DarkColors = darkColorScheme(
    primary = OceanLight, onPrimary = Color(0xFF00344D),
    primaryContainer = Color(0xFF004C6B), onPrimaryContainer = OceanMist,
    secondary = Color(0xFFB0CCDC), onSecondary = Color(0xFF1D3340),
    secondaryContainer = Color(0xFF344B59), onSecondaryContainer = Color(0xFFD0E6F4),
    tertiary = SeaFoam, onTertiary = Color(0xFF00382F),
    tertiaryContainer = Color(0xFF005047), onTertiaryContainer = Color(0xFF9EF2E1),
    background = DeepSea, onBackground = Color(0xFFDCE9F2),
    surface = Color(0xFF0B202D), onSurface = Color(0xFFDCE9F2),
    surfaceVariant = Color(0xFF304451), onSurfaceVariant = Color(0xFFB8CAD6),
    surfaceContainerLowest = Color(0xFF04131D), surfaceContainerLow = Color(0xFF102733),
    surfaceContainer = Color(0xFF162E3B), surfaceContainerHigh = Color(0xFF203845),
    surfaceContainerHighest = Color(0xFF2B4350),
    outline = Color(0xFF849AA8), outlineVariant = Color(0xFF3B5260),
)

@Composable
fun LibreBugTheme(darkTheme: Boolean = isSystemInDarkTheme(), content: @Composable () -> Unit) {
    MaterialTheme(colorScheme = if (darkTheme) DarkColors else LightColors,
        typography = Typography, content = content)
}
