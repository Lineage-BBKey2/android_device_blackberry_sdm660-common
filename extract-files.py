#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: 2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

import hashlib
from pathlib import Path
from runpy import run_path

# Also works when this module is loaded by the Athena/Luna extractor.
fixup_iwlan_network_list = run_path(
    str(Path(__file__).with_name('key2_iwlan_patch.py'))
)["fixup_iwlan_network_list"]

from extract_utils.fixups_blob import (
    blob_fixup,
    blob_fixups_user_type,
)
from extract_utils.fixups_lib import (
    lib_fixup_remove,
    lib_fixups,
    lib_fixups_user_type,
)
from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)

import extract_utils.tools
extract_utils.tools.DEFAULT_PATCHELF_VERSION = '0_9'

namespace_imports = [
    'device/blackberry/sdm660-common',
    'hardware/qcom-caf/msm8998',
    'hardware/qcom-caf/wlan',
    'vendor/qcom/opensource/dataservices',
    'vendor/qcom/opensource/data-ipa-cfg-mgr-legacy-um',
    'vendor/qcom/opensource/display',
]

def lib_fixup_vendor_suffix(lib: str, partition: str, *args, **kwargs):
    return f'{lib}_{partition}' if partition == 'vendor' else None

lib_fixups: lib_fixups_user_type = {
    **lib_fixups,
    (
        'libtrueportrait',
        'vendor.qti.hardware.fm@1.0',
        'vendor.qti.hardware.mwqemadapter@1.0',
    ): lib_fixup_vendor_suffix,
}

def fixup_time_daemon(_ctx, _file, file_path, *args, **kwargs):
    # The Qualcomm time daemon passes an uninitialized socklen_t to
    # accept(), which can cause EINVAL and prevent time persistence.
    # The returned peer address is unused, so use accept(fd, NULL, NULL).
    path = Path(file_path)
    data = path.read_bytes()
    digest = hashlib.sha256(data).hexdigest()

    original_sha256 = (
        '007abcd14a1a6bb91291c94cbaecb5cb6'
        'dce9bbb80e7657422086e1ed0f1956d'
    )
    patched_sha256 = (
        'cd18c90fc9a5c1b5deb2338573987b2fb'
        '69a510b2008f79fa5289e699a07fbe7'
    )

    # Allow extraction from an already corrected LineageOS build.
    if digest == patched_sha256:
        return

    if digest != original_sha256:
        raise RuntimeError(
            f'time_daemon: unexpected SHA-256: {digest}'
        )

    offset = 0x3bc4

    # add x1, sp, #16
    # sub x2, x29, #72
    old = bytes.fromhex('e1 43 00 91 a2 23 01 d1')

    # mov x1, xzr
    # mov x2, xzr
    new = bytes.fromhex('e1 03 1f aa e2 03 1f aa')

    if data[offset:offset + len(old)] != old:
        raise RuntimeError(
            'time_daemon: unexpected original instructions'
        )

    patched = data[:offset] + new + data[offset + len(old):]

    if hashlib.sha256(patched).hexdigest() != patched_sha256:
        raise RuntimeError(
            'time_daemon: patched checksum mismatch'
        )

    path.write_bytes(patched)


blob_fixups: blob_fixups_user_type = {
    ('vendor/lib/vendor.qti.hardware.qteeconnector@1.0.so',
     'vendor/lib64/vendor.qti.hardware.qteeconnector@1.0.so',
     'vendor/lib64/vendor.qti.hardware.tui_comm@1.0_vendor.so',
     'system/lib64/com.qualcomm.qti.ant@1.0.so',
     'vendor/lib64/com.quicinc.cne.server@2.0.so',
     'vendor/lib/com.quicinc.cne.server@2.0.so'
     ): blob_fixup()
        .replace_needed('libhidlbase.so', 'libhidlbase-v32.so'),
    ('vendor/bin/hw/vendor.qti.hardware.tui_comm@1.0-service-qti',
     'vendor/bin/hw/android.hardware.drm@1.0-service.widevine'
     ): blob_fixup()
        .add_needed('libbase_shim.so'),
    # Filter UNKNOWN entries without discarding a later valid IWLAN network.
    'vendor/lib64/libril-qc-hal-qmi.so': blob_fixup()
        .call(fixup_iwlan_network_list, need_tmp_dir=False),
    # Fix uninitialized accept() address length in Qualcomm time daemon.
    'vendor/bin/time_daemon': blob_fixup()
        .call(fixup_time_daemon, need_tmp_dir=False),
    'system_ext/lib64/lib-imscamera.so': blob_fixup()
        .add_needed('libgui_shim.so'),
    'system_ext/lib64/lib-imsvideocodec.so': blob_fixup()
        .add_needed('libgui_shim.so')
        .replace_needed('libqdMetaData.so', 'libqdMetaData.system.so'),
    'vendor/etc/izat.conf': blob_fixup()
        .regex_replace('PROCESS_STATE=ENABLED', 'PROCESS_STATE=DISABLED'),
}  # fmt: skip

module = ExtractUtilsModule(
    'sdm660-common',
    'blackberry',
    blob_fixups=blob_fixups,
    lib_fixups=lib_fixups,
    namespace_imports=namespace_imports,
)

if __name__ == '__main__':
    utils = ExtractUtils.device(module)
    utils.run()
