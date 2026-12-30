// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
package fwstub;

import java.util.HashMap;
import java.util.Map;

/**
 * The car's side of the MOST bus ("vehicle area"), as the unit's applications hear it from the
 * car's gateway and control units:
 *
 *   Vehicle (0x05, instance 0x10): clamps, the car's speed (1/100 km/h), the reverse gear
 *     (VehicleInfo) -- the speed-dependent volume and the parking screens follow them;
 *   SystemSetup (0x10, 0x10): the car's type (VehicleType: the car drawn on the parking screens)
 *     and equipment (ExternalSetupConfig: bit 2 parking sensors, bit 4 a camera control unit,
 *     bit 16 TV), which the parking application reads; on the Phaeton (RNS 810) also the K-CAN's
 *     state, the auxiliary heating and the solar roof (the car has neither);
 *   OpticalParkingSystem (0xF0, 0x10): the parking sensors (PDC): their setup (front and rear,
 *     four sectors each), the distances per sector (255 = nothing) and the request to show the
 *     parking screen (PresentationControl: the control unit's request, the unit's answer);
 *   HEVAC (0x71, 0x10): the climate control, two zones; a change of its temperature asks for the
 *     climate pop-up (POPUP_INFO and PresentationControl, as with the parking screen);
 *   DVBT_TV_Tuner (0x42, 0x10): the TV tuner box, with its AV inputs (AUX video): available when
 *     coded; its source switch says whose picture is on the unit's video input 3 (TV or AUX:
 *     the video files the host's menu assigns them, fwstub.Playback).
 *
 * Get requests and notifications are answered with the statuses below; a Set is confirmed with
 * its status. The menu's Car items change the state: speed, reverse gear (the parking sensors
 * then see an obstacle coming closer behind the car), the climate's temperature.
 */
final class Car {
    private Car() {}

    static final int VEHICLE = 0x05, SETUP = 0x10, OPS = 0xF0, HEVAC = 0x71, TV = 0x42, INST = 0x10;
    static final int NOTIFICATION = 1;
    static final byte OP_STATUS = 0x0C;

    // Vehicle
    static final int CLAMP_STATUS = 512, CAR_SPEED = 518, VEHICLE_INFO = 544, PARKING_AID_AUDIO_ATTENUATION = 550, TRUNK_LID = 561;
    // SystemSetup
    static final int VEHICLE_TYPE = 514, EXTERNAL_SETUP_CONFIG = 515, CONTROL_ELEMENTS_CONFIG = 516;
    // SystemSetup, the Phaeton's (RNS 810) functions: the K-CAN's state, the auxiliary heating, the solar roof
    static final int SYSTEM_STATUS = 517, AUX_HEATING_CONFIG = 529, AUX_HEATING_ACTIVATION = 530, SOLAR_ROOF_CONFIG = 533,
                     SOLAR_ROOF = 535;
    // OpticalParkingSystem
    static final int FBLOCK_AVAILABILITY = 512, FSG_SETUP = 528, FSG_OPERATION_STATE = 529, SOUND_FRONT = 530, SOUND_REAR = 531,
                     DISTANCE_FRONT = 532, DISTANCE_REAR = 533, PRESENTATION_CONTROL = 534, APS_MUTE = 535, DISPLAY = 536,
                     TRAILER = 544, DISTANCE_RIGHT = 545, DISTANCE_LEFT = 546;
    // DVBT_TV_Tuner (TV_FBLOCK_AVAILABILITY = 512): its sources (0 TV, 1 AV1 -- AUX video --, 2 AV2) go out on
    // the unit's video input 3, chosen with SwitchSource
    static final int TV_FSG_SETUP = 526, TV_FSG_OPERATION_STATE = 527, TUNED_PROGRAM = 528, TUNE_TO = 529, TUNE_UP = 530,
                     TUNE_DOWN = 531, TV_SOURCE = 533, SWITCH_SOURCE = 534, TUNER_STATUS = 543, TV_DISPLAY_NOTIFICATION = 552;
    static final byte OP_PROCESSING = 0x0B;
    // HEVAC (climate control)
    static final int HEVAC_FSG_SETUP = 528, HEVAC_FSG_OPERATION_STATE = 529, POPUP_INFO = 536, HEVAC_PRESENTATION_CONTROL = 537,
                     POP_UP_TIME = 540, LEFT_TEMPERATURE = 544, RIGHT_TEMPERATURE = 560;

    /** The car's state, changed by the host's menu. */
    static volatile int speedKmh = 0;
    static volatile boolean reverse = false;
    static volatile boolean pdc = !"no".equals(HostMenu.SETTINGS.getProperty("pdc"));   // the car has parking sensors
    static volatile int obstacle = 255;          // the rear obstacle's distance (the sensors' units), 255 none
    static volatile int display = 0;             // the unit's display state for the parking screen
    static volatile int response = 0;            // the unit's answer to the parking screen request (aSG_Response)
    static volatile boolean tv = "yes".equals(HostMenu.SETTINGS.getProperty("tv"));     // the TV tuner (with its AV inputs)
    /** The cluster's control elements: a multifunction steering wheel (MFL) and the wiper stalk's
     *  buttons (SCC, steering column control; LSS in the firmware). */
    static volatile boolean mfl = !"no".equals(HostMenu.SETTINGS.getProperty("mfl"));
    static volatile boolean scc = "yes".equals(HostMenu.SETTINGS.getProperty("scc"));
    static volatile int tvSource = 0;            // the tuner's source on the video output
    static volatile int tvDisplay = 0;           // TVDisplayNotification: 1 the unit shows the tuner's picture, 0 not
    static volatile int leftTemp = 220, rightTemp = 220;   // the climate's set temperatures, 1/10 degC
    static volatile boolean auxHeating = false, solarRoof = false;   // their states (the car has neither)
    static volatile int climateRequest = 0, climateResponse = 0, popupIndex = 15;
    static final Map<Integer, Integer> DEVICES = new HashMap<>();   // function block -> the device id its messages came with

    static boolean handles(int fblock, int inst) {
        return inst == INST && (fblock == VEHICLE || fblock == SETUP || fblock == OPS || fblock == TV || fblock == HEVAC);
    }

    /** A message of the unit to one of the car's function blocks. */
    static boolean send(int dev, int fblock, int inst, int fkt, int op, byte[] data) {
        DEVICES.put(fblock, dev);
        if (fkt == NOTIFICATION) {           // [0 SetAll | 1 SetFunction, address, functions...]
            if (op == 0 && data != null && data.length > 0) {
                if (data[0] == 0) for (int f : functions(fblock)) status(fblock, f);
                else for (int i = 3; i + 1 < data.length; i += 2) status(fblock, ((data[i] & 0xFF) << 8) | (data[i + 1] & 0xFF));
            }
            return true;
        }
        if (op == 1) {                       // Get
            status(fblock, fkt);
            return true;
        }
        if (fblock == TV && (fkt == SWITCH_SOURCE || fkt == TUNE_TO || fkt == TUNE_UP || fkt == TUNE_DOWN)) {
            if (op == 2 && data != null) {   // StartResult: processing, then the result
                if (fkt == SWITCH_SOURCE && data.length > 0) {
                    tvSource = data[0] & 0xFF;
                    Agent.note("host: TV tuner", "source " + tvSource);
                    Playback.videoInputsChanged();
                }
                byte[] result = data.clone();
                Most.REPLIES.execute(() -> Most.reply(device(TV), TV, INST, fkt, OP_PROCESSING, new byte[0]));
                Most.REPLIES.execute(() -> Most.reply(device(TV), TV, INST, fkt, OP_STATUS, result));
                if (fkt == SWITCH_SOURCE) status(TV, TV_SOURCE);
                else status(TV, TUNED_PROGRAM);
            }
            return true;
        }
        if (op == 0 || op == 2) {            // Set, SetGet
            if (fblock == TV && fkt == TV_DISPLAY_NOTIFICATION && data != null && data.length > 0) {
                // the unit's request (0) or release (16) of the tuner's picture; the tuner answers
                // with its state (bit 0: displaying) -- an echo of the request reads as "released"
                // and the unit asks again, without end
                tvDisplay = (data[0] & 16) == 0 ? 1 : 0;
                status(fblock, fkt);
            } else if (fblock == HEVAC && fkt == HEVAC_PRESENTATION_CONTROL && data != null && data.length > 0) {
                climateResponse = data[0] & 0xFF;
                status(fblock, fkt);
            } else if (fblock == OPS && fkt == PRESENTATION_CONTROL && data != null && data.length > 0) {
                response = data[0] & 0xFF;   // the unit's answer: confirmed with the request standing
                status(fblock, fkt);
            } else if (fblock == OPS && fkt == DISPLAY && data != null && data.length > 0) {
                display = data[0] & 0xFF;
                status(fblock, fkt);
            } else if (fblock == SETUP && (fkt == AUX_HEATING_ACTIVATION || fkt == SOLAR_ROOF) && data != null && data.length > 0) {
                if (fkt == AUX_HEATING_ACTIVATION) auxHeating = data[0] != 0; else solarRoof = data[0] != 0;
                // the K-CAN's state and the roof's valid state first: the auxiliary heating sets the
                // heater at its run-up, before it has asked for them, and would take this answer
                // and send it straight back (see status)
                status(fblock, SYSTEM_STATUS);
                status(fblock, SOLAR_ROOF);
                status(fblock, fkt);
            } else if (data != null) {
                reply(fblock, fkt, data.clone());
            }
        }
        return true;
    }

    static int[] functions(int fblock) {
        switch (fblock) {
            case VEHICLE: return new int[]{CLAMP_STATUS, CAR_SPEED, VEHICLE_INFO, PARKING_AID_AUDIO_ATTENUATION, TRUNK_LID};
            case SETUP: return new int[]{VEHICLE_TYPE, EXTERNAL_SETUP_CONFIG, CONTROL_ELEMENTS_CONFIG, SYSTEM_STATUS, AUX_HEATING_CONFIG,
                                         AUX_HEATING_ACTIVATION, SOLAR_ROOF_CONFIG, SOLAR_ROOF};
            case OPS: return new int[]{FBLOCK_AVAILABILITY, FSG_SETUP, FSG_OPERATION_STATE, DISTANCE_FRONT, DISTANCE_REAR,
                                       DISTANCE_LEFT, DISTANCE_RIGHT, PRESENTATION_CONTROL, APS_MUTE, TRAILER};
            case TV: return new int[]{FBLOCK_AVAILABILITY, TV_FSG_SETUP, TV_FSG_OPERATION_STATE, TUNER_STATUS, TV_SOURCE, TUNED_PROGRAM,
                                      TV_DISPLAY_NOTIFICATION};
            case HEVAC: return new int[]{FBLOCK_AVAILABILITY, HEVAC_FSG_SETUP, HEVAC_FSG_OPERATION_STATE, POP_UP_TIME, LEFT_TEMPERATURE,
                                         RIGHT_TEMPERATURE, POPUP_INFO, HEVAC_PRESENTATION_CONTROL};
            default: return new int[0];
        }
    }

    /** A function's status, if the car has one for it. */
    static void status(int fblock, int fkt) {
        byte[] d = null;
        if (fblock == VEHICLE) {
            switch (fkt) {
                case CLAMP_STATUS: d = new byte[]{1, 1, 0}; break;                        // S contact, terminal 15 on, 50 off
                case CAR_SPEED: {
                    int v = Math.max(0, speedKmh) * 100;
                    d = new byte[]{0, 0, 0, 0, (byte) (v >> 8), (byte) v, 0, 0};         // all: status, source, speed, wheel
                    break;
                }
                case VEHICLE_INFO: d = new byte[]{0, 0, 0, (byte) (reverse ? 1 : 0)}; break;
                case PARKING_AID_AUDIO_ATTENUATION: d = new byte[]{0}; break;
                case TRUNK_LID: d = new byte[]{0}; break;
                default: break;
            }
        } else if (fblock == SETUP) {
            if (fkt == EXTERNAL_SETUP_CONFIG) d = new byte[]{0, (byte) ((pdc ? 2 : 0) | (tv ? 16 : 0))};
            // class, brand, body, generation: the parking screens' car (ops CarType, keyed brand, class,
            // generation, body: "0, 3, 5, 5" = its car 1)
            if (fkt == VEHICLE_TYPE) d = new byte[]{3, 0, 5, 5, 0};
            // the multifunction steering wheel (MFL) and the wiper stalk's buttons (SCC); the cluster
            // manager waits for this before it talks to the cluster
            if (fkt == CONTROL_ELEMENTS_CONFIG) d = new byte[]{(byte) (mfl ? 1 : 0), (byte) (scc ? 1 : 0)};
            // The Phaeton's: the K-CAN active (0), and the solar roof's state valid. The auxiliary heating
            // application (AuxHeating) takes the heater's status only while the K-CAN is asleep or the
            // roof's state is invalid, and then sends it straight back as its own SetGet: with an invalid
            // state each answer is taken and sent back, without end.
            if (fkt == SYSTEM_STATUS) d = new byte[]{0, 1};
            if (fkt == AUX_HEATING_CONFIG || fkt == SOLAR_ROOF_CONFIG) d = new byte[]{0};
            if (fkt == AUX_HEATING_ACTIVATION) d = new byte[]{(byte) (auxHeating ? 1 : 0)};
            if (fkt == SOLAR_ROOF) d = new byte[]{(byte) (solarRoof ? 1 : 0), 1};
        } else if (fblock == OPS) {
            switch (fkt) {
                case FBLOCK_AVAILABILITY: d = new byte[]{(byte) (pdc ? 0 : 2)}; break;
                case FSG_SETUP: d = new byte[]{0x0C, 4, 4}; break;                          // front and rear sensors, 4 sectors each
                case FSG_OPERATION_STATE: d = new byte[]{0}; break;
                case DISTANCE_FRONT: case DISTANCE_LEFT: case DISTANCE_RIGHT: d = new byte[]{(byte) 255, (byte) 255, (byte) 255, (byte) 255}; break;
                case DISTANCE_REAR: {
                    int o = reverse ? obstacle : 255;
                    int side = o >= 255 ? 255 : Math.min(254, o + 15);
                    d = new byte[]{(byte) side, (byte) o, (byte) o, (byte) side};
                    break;
                }
                case PRESENTATION_CONTROL: d = new byte[]{(byte) response, (byte) (pdc && reverse ? 1 : 0)}; break;
                case DISPLAY: d = new byte[]{(byte) display}; break;
                case APS_MUTE: d = new byte[]{0}; break;
                case TRAILER: d = new byte[]{0}; break;
                case SOUND_FRONT: case SOUND_REAR: d = new byte[]{4, 4}; break;
                default: break;
            }
        }
        else if (fblock == TV) {
            switch (fkt) {
                case FBLOCK_AVAILABILITY: d = new byte[]{(byte) (tv ? 0 : 2)}; break;
                case TV_FSG_SETUP: case TV_FSG_OPERATION_STATE: case TUNER_STATUS: d = new byte[]{0}; break;
                case TV_SOURCE: d = new byte[]{(byte) tvSource}; break;
                case TV_DISPLAY_NOTIFICATION: d = new byte[]{(byte) tvDisplay}; break;
                case TUNED_PROGRAM: {   // the program: an id, its name, a second name, three flags
                    java.io.ByteArrayOutputStream o = new java.io.ByteArrayOutputStream();
                    o.write(0); o.write(0); o.write(0); o.write(1);
                    for (String s : new String[]{"Video", ""}) {
                        o.write(2);   // UTF-8
                        byte[] b = s.getBytes(java.nio.charset.StandardCharsets.UTF_8);
                        o.write(b, 0, b.length);
                        o.write(0);
                    }
                    o.write(0); o.write(0); o.write(0);
                    d = o.toByteArray();
                    break;
                }
                default: break;
            }
        }
        else if (fblock == HEVAC) {
            switch (fkt) {
                case FBLOCK_AVAILABILITY: case HEVAC_FSG_OPERATION_STATE: d = new byte[]{0}; break;
                case HEVAC_FSG_SETUP: d = new byte[]{2, 0, 0, 0, 0}; break;                  // two zones
                case POP_UP_TIME: d = new byte[]{2}; break;                                     // 5 s
                case LEFT_TEMPERATURE: d = new byte[]{(byte) (leftTemp - 100), 0}; break;       // (t - 10 degC) / 0.1, Celsius
                case RIGHT_TEMPERATURE: d = new byte[]{(byte) (rightTemp - 100), 0}; break;
                case POPUP_INFO: d = new byte[]{(byte) popupIndex, 1, 0}; break;                // what changed, where (left front)
                case HEVAC_PRESENTATION_CONTROL: d = new byte[]{(byte) climateResponse, (byte) climateRequest}; break;
                default: break;
            }
        }
        if (d != null) reply(fblock, fkt, d);
    }

    /**
     * The climate's left temperature changed (the menu, as the car's climate panel): the new
     * temperature, then the pop-up's request (POPUP_INFO: temperature, left front; the request to
     * show it), withdrawn after the pop-up's time.
     */
    static synchronized void changeTemperature(int tenths) {
        leftTemp = Math.max(160, Math.min(290, leftTemp + tenths));
        status(HEVAC, LEFT_TEMPERATURE);
        popupIndex = 1;
        status(HEVAC, POPUP_INFO);
        climateRequest = 1;
        status(HEVAC, HEVAC_PRESENTATION_CONTROL);
        Agent.note("host: car", "climate left " + (leftTemp / 10.0) + " degC");
        final int shown = leftTemp;
        Thread close = new Thread(() -> {
            Host.sleep(5000);
            synchronized (Car.class) {
                if (leftTemp != shown) return;   // changed again: that change's pop-up closes it
                climateRequest = 0;
                popupIndex = 15;
                status(HEVAC, POPUP_INFO);
                status(HEVAC, HEVAC_PRESENTATION_CONTROL);
            }
        }, "fwstub host: climate pop-up");
        close.setDaemon(true);
        close.start();
    }

    static int device(int fblock) {
        Integer dev = DEVICES.get(fblock);
        return dev == null ? 0x100 : dev;
    }

    static void reply(int fblock, int fkt, byte[] d) {
        Integer dev = DEVICES.get(fblock);
        int device = dev == null ? 0x100 : dev;
        Most.REPLIES.execute(() -> Most.reply(device, fblock, INST, fkt, OP_STATUS, d));
    }

    // ---- the menu's changes

    static volatile int menuSpeed = 0;

    /** The menu's speed: the car's, unless the navigation's simulated drive is on. */
    static void setSpeed(int kmh) {
        menuSpeed = kmh;
        speedKmh = kmh;
        status(VEHICLE, CAR_SPEED);
        Agent.note("host: car", "speed " + kmh + " km/h");
        follow();
    }

    static Thread follower;

    /**
     * While guidance drives the simulated car (navserver's drive, its query on 127.0.0.1:4730),
     * the car's speed is the drive's: the speed-dependent volume and the camera's speed limit
     * follow it; without guidance, the menu's.
     */
    static synchronized void follow() {
        if (follower != null) return;
        follower = new Thread(() -> {
            while (true) {
                Host.sleep(1000);
                int kmh = menuSpeed;
                try (java.net.Socket s = new java.net.Socket("127.0.0.1", Traffic.NAV_PORT)) {
                    s.setSoTimeout(2000);
                    s.getOutputStream().write("drive\n".getBytes(java.nio.charset.StandardCharsets.US_ASCII));
                    String[] f = new java.io.BufferedReader(new java.io.InputStreamReader(s.getInputStream(), java.nio.charset.StandardCharsets.US_ASCII))
                                     .readLine().trim().split(" ");
                    if (f.length >= 2 && f[0].equals("1")) kmh = Integer.parseInt(f[1]);
                } catch (Exception e) {
                    // navserver not there: the menu's speed
                }
                if (kmh != speedKmh) {
                    speedKmh = kmh;
                    status(VEHICLE, CAR_SPEED);
                }
            }
        }, "fwstub host: car speed");
        follower.setDaemon(true);
        follower.start();
    }

    static Thread parking;

    /** Reverse gear in or out: the parking sensors start, an obstacle comes closer behind the car. */
    static synchronized void setReverse(boolean on) {
        reverse = on;
        obstacle = on ? 150 : 255;
        status(VEHICLE, VEHICLE_INFO);
        if (pdc) {                           // the sensors ask for the parking screen (Display 2: ready); the
            display = on ? 2 : 0;            // unit asks for Display 1 once its screen is up, which is confirmed
            status(OPS, PRESENTATION_CONTROL);
            status(OPS, DISPLAY);
            status(OPS, DISTANCE_REAR);
        }
        Agent.note("host: car", on ? "reverse gear in" : "reverse gear out");
        if (on && parking == null) {
            parking = new Thread(() -> {
                while (reverse) {
                    Host.sleep(400);
                    if (!reverse) break;
                    if (obstacle > 25) obstacle -= 5;
                    if (pdc) status(OPS, DISTANCE_REAR);
                }
                synchronized (Car.class) { parking = null; }
            }, "fwstub host: parking sensors");
            parking.setDaemon(true);
            parking.start();
        }
    }
}
