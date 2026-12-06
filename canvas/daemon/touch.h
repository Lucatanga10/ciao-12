#ifndef OJBS_TOUCH_H
#define OJBS_TOUCH_H

/*
 * Touch input reader for camera rotation tracking.
 * Reads /dev/input/eventN in a background thread, tracks right-side
 * touches (camera look zone), integrates deltas into yaw/pitch.
 */

/* Start the reader thread. Returns 0 on success, -1 if no touchscreen. */
int touch_init(void);

/* Stop the reader thread and close the device. */
void touch_stop(void);

/* Thread-safe read of current yaw and pitch (degrees). */
void touch_get(double *yaw, double *pitch);

/* Reset yaw and pitch to zero (recalibration). */
void touch_reset(void);

/* Number of SYN_REPORT events processed (diagnostic). */
int touch_events(void);

#endif /* OJBS_TOUCH_H */
