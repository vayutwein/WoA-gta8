/** @file
  SprdButtonDxe.h

  Samsung Galaxy Tab A8 10.5 (2021) (gta8 / SM-X200) button definitions.

  Pin mapping taken from the mainline device tree gpio-keys node:
    Power  : PMIC EIC pin 1  (active low)   -> 0x140 + 1 = 0x141
    Vol+   : AP GPIO pin 125 (active low)   -> 0x7D
    Vol-   : PMIC EIC pin 4  (active high)  -> 0x140 + 4 = 0x144

  Copyright (c) 2026, Project Silicium contributors. All rights reserved.<BR>

  SPDX-License-Identifier: GPL-2.0-only
**/

#ifndef _SPRD_BUTTON_DXE_H_
#define _SPRD_BUTTON_DXE_H_

#define GPIO_KEY_VOLUP       0x7D   /* AP GPIO125, active low  */
#define GPIO_KEY_VOLDOWN     0x144  /* PMIC EIC4,  active high */
#define GPIO_KEY_POWER       0x141  /* PMIC EIC1,  active low  */

#endif /* _SPRD_BUTTON_DXE_H_ */
