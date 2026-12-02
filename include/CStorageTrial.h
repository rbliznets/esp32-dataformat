#pragma once

/** Flash write barrier during the OTA trial, before the boot slot is VALID.
 * Does not block otadata: the bootloader must be able to confirm/roll back.
 * Normal application services must wait until the trial has been resolved.
 */
class CStorageTrial
{
public:
    static void protect();
    static bool clean();    ///< Active protection with no attempted shared-storage mutation.
    static void release();  ///< Call only after successful mark VALID.
};
