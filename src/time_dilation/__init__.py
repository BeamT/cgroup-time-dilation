# SPDX-License-Identifier: GPL-2.0-only
"""Control plane for the time_dilation kernel module.

cgroups     tag and clear cgroups, and find the cgroup of a container
launch      start a process so that its clock is dilated from the first read
network     stretch the kernel's own TCP and ARP timers, which the module can't
controller  raise the factor while running, from what a simulation measures
"""
