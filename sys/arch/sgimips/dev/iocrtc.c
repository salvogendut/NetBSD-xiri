/*	$NetBSD$	*/

/*-
 * Copyright (c) 2026 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * This code is derived from software contributed to The NetBSD Foundation
 * by the Xiri project.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

/*
 * Octane base I/O.  Two IOC3 bytebus chip selects feed the index
 * and data ports of the Dallas clock.  Bank 0 also contains PROM
 * settings, so access the century only with bank 1 selected.
 */

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/device.h>
#include <sys/systm.h>

#include <dev/clock_subr.h>
#include <dev/ic/ds1687reg.h>
#include <machine/autoconf.h>
#include <machine/intr.h>
#include <machine/machtype.h>
#include <machine/sysconf.h>

#define	IOC3_RTC_ADDR	0x1f6a0000UL	/* Bytebus DEV1 */
#define	IOC3_RTC_INDEX	0
#define	IOC3_RTC_DATA	0x20000		/* Bytebus DEV2 */
#define	DS1687_PM	0x80

struct iocrtc_softc {
	bus_space_handle_t sc_ioh;
	struct todr_chip_handle sc_todr;
};

static int	iocrtc_match(device_t, cfdata_t, void *);
static void	iocrtc_attach(device_t, device_t, void *);
static int	iocrtc_gettime(todr_chip_handle_t, struct clock_ymdhms *);
static int	iocrtc_settime(todr_chip_handle_t, struct clock_ymdhms *);

CFATTACH_DECL_NEW(iocrtc, sizeof(struct iocrtc_softc),
    iocrtc_match, iocrtc_attach, NULL, NULL);

static int
iocrtc_match(device_t parent, cfdata_t match, void *aux)
{
	struct mainbus_attach_args *ma = aux;

	return mach_type == MACH_SGI_IP30 && ma->ma_addr == IOC3_RTC_ADDR;
}

static void
iocrtc_attach(device_t parent, device_t self, void *aux)
{
	struct iocrtc_softc *sc = device_private(self);
	struct mainbus_attach_args *ma = aux;

	aprint_naive("\n");
	if (bus_space_map(normal_memt, ma->ma_addr, IOC3_RTC_DATA + 1, 0,
	    &sc->sc_ioh) != 0) {
		aprint_error(": cannot map IOC3 clock ports\n");
		return;
	}
	aprint_normal(": Dallas DS1685/DS1687 real-time clock\n");
	sc->sc_todr.todr_dev = self;
	sc->sc_todr.todr_gettime_ymdhms = iocrtc_gettime;
	sc->sc_todr.todr_settime_ymdhms = iocrtc_settime;
	todr_attach(&sc->sc_todr);
}

static uint8_t
iocrtc_read(struct iocrtc_softc *sc, uint8_t reg)
{
	bus_space_write_1(normal_memt, sc->sc_ioh, IOC3_RTC_INDEX, reg);
	bus_space_barrier(normal_memt, sc->sc_ioh, IOC3_RTC_INDEX, 1,
	    BUS_SPACE_BARRIER_WRITE);
	return bus_space_read_1(normal_memt, sc->sc_ioh, IOC3_RTC_DATA);
}

static void
iocrtc_write(struct iocrtc_softc *sc, uint8_t reg, uint8_t value)
{
	bus_space_write_1(normal_memt, sc->sc_ioh, IOC3_RTC_INDEX, reg);
	bus_space_barrier(normal_memt, sc->sc_ioh, IOC3_RTC_INDEX, 1,
	    BUS_SPACE_BARRIER_WRITE);
	bus_space_write_1(normal_memt, sc->sc_ioh, IOC3_RTC_DATA, value);
	bus_space_barrier(normal_memt, sc->sc_ioh, IOC3_RTC_DATA, 1,
	    BUS_SPACE_BARRIER_WRITE);
}

enum { SEC, MINUTE, HOUR, DAY, MONTH, YEAR, CENTURY, WEEKDAY };
static const uint8_t iocrtc_regs[] = {
	DS1687_SEC, DS1687_MIN, DS1687_HOUR, DS1687_DOM, DS1687_MONTH,
	DS1687_YEAR, DS1687_BANK1_CENTURY, DS1687_DOW
};

/* Avoid reading a partial update.  Bound the wait for a stopped clock. */
static int
iocrtc_ready(struct iocrtc_softc *sc, uint8_t *a)
{
	for (int i = 0; i < 200; i++) {
		*a = iocrtc_read(sc, DS1687_CONTROLA);
		if ((*a & DS1687_UIP) == 0)
			return 0;
		delay(10);
	}
	return ETIMEDOUT;
}

static int
iocrtc_gettime(todr_chip_handle_t handle, struct clock_ymdhms *dt)
{
	struct iocrtc_softc *sc = device_private(handle->todr_dev);
	uint8_t a, b, t[__arraycount(iocrtc_regs)];
	int s, error = EIO;

	s = splhigh();
	b = iocrtc_read(sc, DS1687_CONTROLB);
	if ((b & DS1687_SET) != 0 ||
	    (iocrtc_read(sc, DS1687_CONTROLD) & DS1687_VRT) == 0) {
		splx(s);
		return EIO;
	}
	for (int retry = 0; retry < 3; retry++) {
		error = iocrtc_ready(sc, &a);
		if (error)
			break;
		iocrtc_write(sc, DS1687_CONTROLA, a | DS1687_BANK1);
		for (size_t i = 0; i < __arraycount(t); i++)
			t[i] = iocrtc_read(sc, iocrtc_regs[i]);
		iocrtc_write(sc, DS1687_CONTROLA, a);
		if (t[SEC] == iocrtc_read(sc, DS1687_SEC) &&
		    (iocrtc_read(sc, DS1687_CONTROLA) & DS1687_UIP) == 0)
			break;
		error = EIO;
	}
	splx(s);
	if (error)
		return error;

	const bool pm = (t[HOUR] & DS1687_PM) != 0;
	if ((b & DS1687_24HRS) == 0)
		t[HOUR] &= ~DS1687_PM;
	if ((b & DS1687_BINARY) == 0) {
		for (size_t i = 0; i < __arraycount(t); i++) {
			if ((t[i] & 0x0f) > 9 || (t[i] >> 4) > 9)
				return EINVAL;
			t[i] = bcdtobin(t[i]);
		}
	}
	if ((b & DS1687_24HRS) == 0) {
		if (t[HOUR] < 1 || t[HOUR] > 12)
			return EINVAL;
		t[HOUR] = t[HOUR] % 12 + (pm ? 12 : 0);
	}
	const unsigned int year = t[CENTURY] * 100 + t[YEAR];
	const int days = days_in_month(t[MONTH]) +
	    (t[MONTH] == 2 && is_leap_year(year));
	if (year < 1970 || t[CENTURY] > 99 || t[YEAR] > 99 ||
	    t[DAY] < 1 || t[DAY] > days || t[HOUR] > 23 ||
	    t[MINUTE] > 59 || t[SEC] > 59)
		return EINVAL;

	dt->dt_year = year;
	dt->dt_mon = t[MONTH];
	dt->dt_day = t[DAY];
	dt->dt_hour = t[HOUR];
	dt->dt_min = t[MINUTE];
	dt->dt_sec = t[SEC];
	dt->dt_wday = t[WEEKDAY] >= 1 && t[WEEKDAY] <= 7
	    ? t[WEEKDAY] - 1 : 0;
	return 0;
}

static int
iocrtc_settime(todr_chip_handle_t handle, struct clock_ymdhms *dt)
{
	struct iocrtc_softc *sc = device_private(handle->todr_dev);
	uint8_t a, b;
	int s, error;

	if (dt->dt_year < 1970 || dt->dt_year > 9999)
		return EINVAL;
	uint8_t t[] = {
		dt->dt_sec, dt->dt_min, dt->dt_hour, dt->dt_day, dt->dt_mon,
		dt->dt_year % 100, dt->dt_year / 100, dt->dt_wday + 1
	};

	s = splhigh();
	error = iocrtc_ready(sc, &a);
	if (error) {
		splx(s);
		return error;
	}
	b = iocrtc_read(sc, DS1687_CONTROLB);
	if ((b & DS1687_24HRS) == 0)
		t[HOUR] = (t[HOUR] + 11) % 12 + 1;
	if ((b & DS1687_BINARY) == 0) {
		for (size_t i = 0; i < __arraycount(t); i++)
			t[i] = bintobcd(t[i]);
	}
	if ((b & DS1687_24HRS) == 0 && dt->dt_hour >= 12)
		t[HOUR] |= DS1687_PM;

	iocrtc_write(sc, DS1687_CONTROLB, b | DS1687_SET);
	iocrtc_write(sc, DS1687_CONTROLA, a | DS1687_BANK1);
	for (size_t i = 0; i < __arraycount(t); i++)
		iocrtc_write(sc, iocrtc_regs[i], t[i]);
	iocrtc_write(sc, DS1687_CONTROLA, a);
	iocrtc_write(sc, DS1687_CONTROLB, b & ~DS1687_SET);
	splx(s);
	return 0;
}
