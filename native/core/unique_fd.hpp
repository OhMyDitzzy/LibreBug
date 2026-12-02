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

#pragma once

#include <cerrno>
#include <fcntl.h>
#include <utility>
#include <unistd.h>

namespace librebug {

class UniqueFd final {
public:
    explicit UniqueFd(int fd = -1) noexcept : fd_(fd) {}
    ~UniqueFd() { reset(); }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset(std::exchange(other.fd_, -1));
        }
        return *this;
    }
    int get() const noexcept { return fd_; }
    void reset(int fd = -1) noexcept {
        const int previous = std::exchange(fd_, fd);
        // Retrying close after EINTR can close a different, newly reused descriptor.
        if (previous >= 0) { ::close(previous); }
    }
    static UniqueFd duplicate(int borrowed) noexcept {
        int duplicate;
        do { duplicate = fcntl(borrowed, F_DUPFD_CLOEXEC, 0); }
        while (duplicate < 0 && errno == EINTR);
        return UniqueFd(duplicate);
    }
private:
    int fd_;
};

}
