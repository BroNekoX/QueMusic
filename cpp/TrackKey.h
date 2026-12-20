// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 QueMusic Contributors

#pragma once

#include <QPair>
#include <QString>

// 在线 ID 由音源分配。保存、比较与查找时需要同时保留来源。
using TrackKey = QPair<QString, int>;
