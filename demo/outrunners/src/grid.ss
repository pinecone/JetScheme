(include "driving.ss")
(include "projection.ss")
(include "surface.ss")
(include "video.ss")

(define GridShot (struct 'GridShot '(camera near far horizon yaw pitch origin)))
(define GridSight (struct 'GridSight '(pitch yaw)))
;; 0x7865..0x7883 publishes values, not a reference to the live vehicle.
;; +0x42 includes the starting offset; +0x46 (travel) does not.
(define GridCar (struct 'GridCar '(x y z number body frame distance lateral travel)))
(define (grid-car position number body frame)
  (GridCar (ref position 'x) (ref position 'y) (ref position 'z) number body frame
           (ref position 'course-distance) (ref position 'lateral) (ref position 'distance)))
(define GridWheels (struct 'GridWheels '(phase first second spin-type spin acceleration passenger)))
(define (idle-grid-wheels) (GridWheels 0 0 0 0 #f #f #f))
(define GridEntry (struct 'GridEntry '(car label? braking? wheels)))

;; 0x14374..0x14459: advance passenger crash animation (delay 1, stops on 0 terminator).
(define (advance-passenger-frame roms car prior body)
  (let* ((program (ref roms 'program))
         (row (* 2 car))
         (body-offset (- body (rom-u16 program (+ 41032 row))))
         (rollover? (and (>= body-offset 0) (< body-offset 116)
                         (zero? (ref program (+ 41144 body-offset))))))
    (cond ((not rollover?) #f)
          ((not prior) 0)
          (else
           (let* ((sprite (rom-u16 program (+ 83578 row)))
                  (base (rom-u32 program (+ 213304 (* 4 sprite))))
                  (offset (+ 4 (* (+ prior 1) 4)))
                  (ptr (if (< base 1048576)
                           (rom-u32 program (+ base offset))
                           (rom-u32 (ref roms 'data) (+ (- base 1048576) offset)))))
             (if (zero? ptr) prior (+ prior 1)))))))

;; 0x9ae0 and 0x9e8a: wheel rotation phase, attachment frames, rear wheel
;; effect (1 = wheelspin smoke, 3 = skid, 5 = off-road dust, 11 = shift exhaust),
;; acceleration puff (0x9c65, sprite 68), and passenger bounce (0x14374).
(define (advance-grid-wheels roms number prior motion body)
  (let* ((program (ref roms 'program))
         (speed (ref motion 'speed)) (old (ref prior 'phase)) (sum (+ old speed))
         (phase (if (and (< old 65536) (>= sum 65536)) 65536 (modulo sum 131072)))
         (new-type (ref motion 'effect))
         (old-type (ref prior 'spin-type))
         (old-frame (ref prior 'spin)))
    (define (wheel frame table)
      (cond ((zero? speed) 0) ((>= frame (ref program (+ table number))) 1) (else (+ frame 1))))
    (define (advance-rear)
      (cond ((and (positive? new-type) (not (= new-type old-type))) (cons new-type 0))
            (old-frame
             (let ((limit (ref program (+ 41432 old-type))))
               (if (< (+ old-frame 1) limit)
                   (cons old-type (+ old-frame 1))
                   (if (positive? new-type) (cons new-type 0) (cons 0 #f)))))
            ((positive? new-type) (cons new-type 0))
            (else (cons 0 #f))))
    (define (effect previous trigger?)
      (cond ((and previous (< previous 4)) (+ previous 1)) (trigger? 0) (else #f)))
    (let ((rear (advance-rear)))
      (GridWheels phase (wheel (ref prior 'first) 41128) (wheel (ref prior 'second) 41136)
                  (car rear) (cdr rear)
                  (effect (ref prior 'acceleration) (ref motion 'accelerating?))
                  (advance-passenger-frame roms number (ref prior 'passenger) body)))))
(define GridSprites (struct 'GridSprites '(shot entry clips hud scenery titles)))
(define GridBatch (struct 'GridBatch '(depth parts)))
(define GridRectangle (struct 'GridRectangle '(part palette x y width height subpixel? alpha)))
(define GridRenderer (struct 'GridRenderer '(view projection profile rows sprite-rotation)))

;; 0x12375 projects a twelve-sample chord onto the horizontal plane
;; before finding pitch. The sign of the divisor matters when facing back.
(define (grid-sight program data window distance)
  (let* ((start (road-point window distance)) (end (road-point window (+ distance 12)))
         (x (- (ref end 'x) (ref start 'x))) (y (- (ref end 'y) (ref start 'y)))
         (z (- (ref end 'z) (ref start 'z)))
         (major (max (abs x) (abs z))) (minor (min (abs x) (abs z)))
         (octant (+ (if (negative? x) 1 0) (if (negative? z) 2 0) (if (>= (abs z) (abs x)) 4 0))))
    (define (angle part whole index)
      (let* ((ratio (quotient (+ (* 1024 part) (quotient whole 2)) whole))
             (arc (rom-u16 data (+ 13312 (* 2 ratio))))
             (sign (signed-half (rom-u16 program (+ 74836 (* 2 index)))))
             (base (rom-u16 program (+ 74820 (* 2 index)))))
        (modulo (+ base (* sign arc)) 4096)))
    (if (zero? major)
        (GridSight 0 0)
        (let* ((yaw (angle minor major octant))
               (axis (if (< octant 4) (road-sine data yaw) (road-cosine data yaw)))
               (run (abs (quotient (+ (* 16384 major) (floor (/ axis 2))) axis))))
          (GridSight (angle (abs y) run (if (negative? y) 4 5)) yaw)))))

;; 0x79a0 runs after the suspension update, unlike 0xaa5e.
(define (grid-origin data radius horizon far tilt)
  (+ (- 256 horizon)
     (quotient (* radius (quotient (* far (road-sine data tilt)) (road-cosine data tilt)))
               (+ radius far))))

;; 0x7285 and 0x14768. The independent countdown object moves by 18
;; world units and three angle units per update. This is not a tick clock.
(define (grid-shot roms window position car remaining)
  (grid-camera-shot roms window position car remaining 0 0 0 0))

;; Straight starting spans. 0xa8d3 shifts the point pair and fraction,
;; not the projection start. 0xaa5e and 0x79a0 sample pitch separately.
(define (grid-camera-shot roms window position car remaining distance pitch-before pitch-after vertical)
  (let* ((program (ref roms 'program)) (data (ref roms 'data))
         (initial (rom-u16 program 29335)) (pitch-offset (* 3 remaining))
         (shift (+ distance (signed-half (rom-u16 program 29327)) (* 18 (- (quotient initial 3) remaining)))))
    (unless (and (integer? remaining) (<= 0 pitch-offset) (<= pitch-offset initial)
                 (integer? car) (<= 0 car) (< car 8)
                 (or (zero? (ref position 'progress))
                     (and (zero? remaining) (>= (ref position 'distance) 0)
                          (<= 0 (ref position 'progress) 65535))))
      (error "Invalid OutRunners grid camera"))
    ;; 0xa89e..0xaac8: the target moves back along the road, but the
    ;; projection still begins at the driver's unshifted distance.
    (let* ((first (ref position 'distance))
           (cur-idx (ref position 'course-distance))
           ;; 0xa6e7 -> r17: camera target interpolation uses the driver's
           ;; curved segment length >> 8, not hardcoded 128.
           (length (floor (/ (segment-length data (road-point window cur-idx)
                                             (road-point window (+ cur-idx 1))
                                             (ref position 'lateral)) 256)))
           (index (+ cur-idx (floor (/ shift 128))))
           (fraction (+ (modulo shift 128) (quotient (ref position 'progress) 256)))
           (target (course-start window first index (ref position 'lateral)))
           (from (grid-sight program data window index))
           (to (grid-sight program data window (+ index 1)))
           (yaw (interpolate-heading (ref from 'yaw) (ref to 'yaw) fraction length (ref to 'yaw)))
           ;; 0xaa20 always sign extends pitch; only yaw tests a quadrant.
           (grade (interpolate-heading (ref from 'pitch) (ref to 'pitch) fraction length 0))
           (base (rom-u16 program (+ 69182 (* 2 car))))
           (tilt (+ (min 512 (max 192 (+ base pitch-before))) pitch-offset))
           (pitch (modulo (+ grade tilt) 4096))
           (radius (rom-u16 program 69176)) (horizon (rom-u16 program 69180))
           ;; 0x71ae: single-entrant projection range index 1 (12288).
           (far (rom-u16 program (+ (rom-u32 program 69172) 2)))
           (reverse (+ pitch 2048)) (cosine (road-cosine data reverse))
           (origin (grid-origin data radius horizon far
                                (+ (min 512 (max 192 (+ base pitch-after))) pitch-offset))))
      (define (offset direction)
        (floor (/ (* radius (floor (/ (* direction cosine) 16384))) 16384)))
      (place-on-road! target data (road-point window index) (road-point window (+ index 1)) fraction length)
      (GridShot (RoadCamera (+ (ref target 'x) (offset (road-sine data yaw)))
                            (- (+ vertical (ref target 'y)) (floor (/ (* radius (road-sine data reverse)) 16384)))
                            (+ (ref target 'z) (offset (road-cosine data yaw))) pitch yaw first)
                (quotient radius 2) far horizon yaw grade origin))))

;; 0x7a95..0x7acc advances one frame toward the steering table entry.
(define (grid-steering-frame program steering previous)
  (let ((target (ref program (+ 38184 steering))))
    (cond ((< previous target) (+ previous 1))
          ((> previous target) (- previous 1))
          (else previous))))

(define (grid-body-number program car pitch reference spinning?)
  (let ((delta (signed-half (* 16 (- pitch 176 reference)))))
    (+ (rom-u16 program (+ (if spinning? 38252 38104) (* 2 car)))
       (min 5 (max 0 (quotient delta 768))))))

;; 0x7ada..0x7b11: sliding/drift body selection (0x957c left, 0x967c right).
(define (grid-slide-body-number program car pitch reference loss wheel)
  (let* ((delta (signed-half (* 16 (- pitch 176 reference))))
         (table (if (>= wheel 128) 38268 38524))
         (index (+ (* 16 car) (min 15 (abs loss)))))
    (+ (rom-u16 program (+ table (* 2 index)))
       (min 5 (max 0 (quotient delta 768))))))

(define (grid-palette program table index)
  (rom-u16 program (sprite-palette-list program (rom-u16 program (+ table (* 2 index))))))

(define (grid-digit roms)
  (ref (read-sprite-frame roms (rom-u16 (ref roms 'program) 41464) 0) 0))

;; 0x9ccc and 0x9fc0 use unscaled dimensions and ignore frame offsets.
(define (set-grid-label! draw roms entry digit? x y scale)
  (let* ((number (ref (ref entry 'car) 'number))
         (part (if digit? (grid-digit roms) (ref (read-sprite-frame roms 27 0) 0)))
         (ix (floor x)) (iy (floor y)) (iscale (floor scale)))
    (set-sprite-rectangle! draw part (grid-palette (ref roms 'program) 41448 number)
                           (+ ix (if digit? 18 -3))
                           (- iy (quotient (* 48 iscale) 256) (if digit? 22 0))
                           (ref part 'width) (ref part 'height))))

(define (grid-body-palette program entry)
  (let ((wheels (ref entry 'wheels)) (number (ref (ref entry 'car) 'number)))
    (+ (rom-u16 program (+ 38780 (* 2 number))) (quotient (ref wheels 'phase) 65536)
       (if (ref entry 'braking?) 2 0))))

(define (grid-body-shape program body number)
  (+ (quotient (- (ref body 'descriptor) (rom-u16 program (+ 41016 (* 2 number)))) 3)
     (if (zero? (bitwise-and (ref body 'flags) 64)) 0 52)))

(define (grid-body-anchors data number shape)
  (+ (- (rom-u32 data (+ 578140 (* 4 number))) 1048576) (* shape 16)))

(define (grid-anchor-offset data body address field scale)
  (let ((value (+ (ref body field) (signed-half (rom-u16 data address)))))
    (/ (* value scale) 256.0)))

;; 0x9b37..0x9c43: check attachment class at 0xa0b8[body - 0xa048[car]].
;; Class 0 (rollover/airborne crash bodies) skips wheel attachments and smoke.
(define (queue-grid-parts! layer roms entry depth x y scale)
  (let* ((program (ref roms 'program)) (data (ref roms 'data))
         (car (ref entry 'car)) (number (ref car 'number)) (row (* 2 number))
         (wheels (ref entry 'wheels)) (spin-type (ref wheels 'spin-type))
         (spin (ref wheels 'spin)) (accel (ref wheels 'acceleration))
         (colors (grid-body-palette program entry))
         (body (ref (read-sprite-frame roms (ref car 'body) (ref car 'frame)) 0))
         (body-offset (- (ref car 'body) (rom-u16 program (+ 41032 row))))
         (class (if (<= 0 body-offset 115) (ref program (+ 41144 body-offset)) 0))
         (attachments? (positive? class))
         (flipped? (positive? (bitwise-and (ref body 'flags) 64)))
         (shape (grid-body-shape program body number))
         (anchors (grid-body-anchors data number shape))
         (base-count (if attachments? 3 1))
         (after-spin (if (and attachments? spin) (+ base-count 2) base-count))
         (after-accel (+ after-spin (if (and attachments? accel) 2 0)))
         (passenger (and (not attachments?) (ref wheels 'passenger)))
         (labels (+ after-accel (if passenger 2 0))))
    (define (offset address field) (grid-anchor-offset data body address field scale))
    (queue-sprite-group! layer depth (+ labels (if (ref entry 'label?) 2 0))
      (lambda (draw index)
        (cond ((zero? index) (set-sprite-subpixel-draw! draw body (rom-u16 program (sprite-palette-list program colors)) x y scale))
              ((>= index labels) (set-grid-label! draw roms entry (> index labels) x y scale))
              ((>= index after-accel)
               ;; 0x14374..0x1443d: passenger crash bounce (sprites 0x1467a, palettes 0x1469a).
               (let* ((slot (+ number (* 8 (- index after-accel))))
                      (id (rom-u16 program (+ 83578 (* 2 slot))))
                      (pal (grid-palette program 83610 slot))
                      (part (ref (read-sprite-frame roms id passenger) 0)))
                 (set-sprite-subpixel-draw! draw part pal x y (min 256.0 scale))))
              ((>= index after-spin)
               (let ((part (- index after-spin)))
                 (set-sprite-subpixel-draw! draw (ref (read-sprite-frame roms 68 accel) part)
                                            (rom-u16 program (+ (sprite-palette-list program 88) (* 2 part))) x y scale)))
              (else
               (let* ((smoke? (>= index 3)) (slot (if smoke? (- index 3) (- index 1)))
                      ;; 0x9b71 exempts car 6's class 1 wheels, not smoke (0x9c4d).
                      (side (if (or flipped? (and (not smoke?) (= number 6) (= class 1)))
                                slot (- 1 slot)))
                      (address (+ anchors (if smoke? 8 0) (* 4 side)))
                      (id (if smoke? (rom-u16 program (+ 41368 (* 32 side) (* 2 spin-type)))
                              (+ shape (rom-u16 program (+ 41048 (* 16 side) row)))))
                      (frame (if smoke? spin (ref wheels (if (zero? side) 'first 'second))))
                      (palette (if smoke? (grid-palette program 41336 spin-type)
                                   (grid-palette program (+ 41096 (* 16 side)) number)))
                      (part (ref (read-sprite-frame roms id frame) 0)))
                 (set-sprite-subpixel-draw! draw part palette
                                            (+ x (offset address 'x)) (+ y (offset (+ address 2) 'y)) scale))))))))

;; 0x9a01..0x9ae0 truncates both shifts, unlike road projection.
(define (project-grid-car roms camera rotation entry queue)
  (define car (ref entry 'car))
  (define (fallback) (queue 448 0 0 256))
  (unless (and (integer? (ref car 'number)) (<= 0 (ref car 'number)) (< (ref car 'number) 8)
               (integer? (ref car 'frame)) (>= (ref car 'frame) 0))
    (error "Invalid OutRunners grid car"))
  (let* ((data (ref roms 'data))
         (x (- (ref car 'x) (ref camera 'x)))
         (y (- (ref car 'y) (ref camera 'y)))
         (z (- (ref car 'z) (ref camera 'z)))
         (depth (camera-depth rotation x y z 0)))
    (if (or (<= depth 64) (>= depth 12288))
        (fallback)
        (let* ((scale (rom-u16 data (+ 631616 (* 2 depth))))
               (across (camera-across rotation x z 0))
               (up (camera-up rotation x y z 0))
               (screen-x (floor (/ (* across scale) 4096)))
               (screen-y (- (floor (/ (* up scale) 4096))))
               (fscale (interpolated-scale data (camera-depth-float rotation x y z))))
          (cond ((or (< screen-x -288) (> screen-x 288) (> screen-y 240)) (fallback))
                (else (queue (rom-u16 data (+ 656192 (* 2 depth)))
                             (/ (* (camera-across-float rotation x z) fscale) 4096.0)
                             (- (/ (* (camera-up-float rotation x y z) fscale) 4096.0))
                             (/ fscale 16.0))))))))

(define (queue-grid-car! layer roms camera rotation entry)
  (project-grid-car roms camera rotation entry
    (lambda (depth x y scale)
      (if (queue-grid-parts! layer roms entry depth x y scale) 'queued 'full))))

(define (make-grid-renderer view)
  (GridRenderer view (make-road-projection) (make-road-profile) (make-road-rows)
                (CameraRotation 0 0 0 0 0 0 0 0)))

(define (scan-grid-road! renderer window shot profile rows)
  (let* ((view (ref renderer 'view)) (roms (ref (ref view 'art) 'roms))
         (projection (ref renderer 'projection)))
    (project-road! projection roms window (ref shot 'camera) (ref shot 'near) (ref shot 'far))
    (read-road-profile! profile projection (ref shot 'horizon))
    (scan-road! rows profile)
    (grid-road-limit profile)))

;; 0x170e3 retains the last projected row even above a hidden span.
(define (grid-road-limit profile)
  (ref (ref (ref profile 'points) (- (ref profile 'count) 1)) 'y))

(define (grid-background-scroll view shot limit)
  (background-scroll (ref (ref (ref view 'art) 'roms) 'data) (ref shot 'yaw) (ref shot 'pitch)
                     (ref shot 'origin) limit (ref view 'turn)))

(define (project-grid! renderer window shot profile rows)
  (grid-background-scroll (ref renderer 'view) shot (scan-grid-road! renderer window shot profile rows)))

;; 0x12aad..0x12ae2 compares against the last EMITTED depth. The
;; sentinel participates in the same unsigned comparison.
(define (queue-grid-clips! sprites clips horizon)
  (let loop ((remaining clips) (depth 65535))
    (unless (null? remaining)
      (let* ((clip (car remaining)) (key (ref clip 'depth)) (height (ref clip 'height)))
        (when (< key depth)
          (unless (queue-sprite-clip! sprites key (if height (+ height horizon -1) 223))
            (error "OutRunners clip exceeds sprite list")))
        (loop (cdr remaining) (min depth key))))))

(define (queue-grid-batch! sprites batch center-only?)
  (let ((parts (ref batch 'parts)))
    (unless (queue-sprite-group! sprites (ref batch 'depth) (vector-length parts)
              (lambda (draw index)
                (let ((rect (ref parts index)))
                  (if (and (ref rect 'subpixel?) (not center-only?))
                      (begin
                        (set-sprite-subpixel-rectangle! draw (ref rect 'part) (ref rect 'palette)
                                                        (ref rect 'x) (ref rect 'y)
                                                        (ref rect 'width) (ref rect 'height))
                        (setf! draw 'alpha (ref rect 'alpha)))
                      (set-sprite-rectangle! draw (ref rect 'part) (ref rect 'palette)
                                             (floor (ref rect 'x)) (floor (ref rect 'y))
                                             (floor (ref rect 'width)) (floor (ref rect 'height))))
                  (setf! draw 'center-only? center-only?))))
      (error "OutRunners batch exceeds sprite list"))))

(define (queue-grid-batches! sprites batches)
  (queue-grid-batches-clipped! sprites batches #f))

(define (queue-grid-batches-clipped! sprites batches center-only?)
  (if (vector? batches)
      (let ((n (vector-length batches)))
        (let loop ((i 0))
          (when (< i n)
            (queue-grid-batch! sprites (ref batches i) center-only?)
            (loop (+ i 1)))))
      (for-each (lambda (batch) (queue-grid-batch! sprites batch center-only?)) batches)))

;; A list retains the camera used for the car, independently of the
;; selected row table. #f denotes a list ending at its first command.
(define (draw-grid-layers! renderer rows video scroll group)
  (let* ((view (ref renderer 'view)) (roms (ref (ref view 'art) 'roms))
         (sprites (ref view 'sprites)) (rotation (ref renderer 'sprite-rotation)))
    (clear-sprite-layer! sprites)
    (when group
      (let ((camera (ref (ref group 'shot) 'camera)) (entry (ref group 'entry)))
        (queue-grid-clips! sprites (ref group 'clips) (ref (ref group 'shot) 'horizon))
        (queue-grid-batches-clipped! sprites (ref group 'hud) #t)
        (when entry
          (rotate-camera! rotation (ref roms 'data) camera)
          (when (eq? 'full (queue-grid-car! sprites roms camera rotation entry))
            (error "OutRunners grid exceeds sprite list")))
        (queue-grid-batches! sprites (ref group 'scenery))
        (queue-grid-batches-clipped! sprites (ref group 'titles) #t)))
    (draw-race-view! view rows video scroll)))

;; Explicit same-sample composition, without assuming a display schedule.
(define (draw-grid! renderer window shot entry)
  (let* ((profile (ref renderer 'profile)) (rows (ref renderer 'rows))
         (scroll (project-grid! renderer window shot profile rows)))
    (draw-grid-layers! renderer rows (still-video (ref renderer 'view) rows (ref profile 'lanes)) scroll
                       (GridSprites shot entry (ref (ref renderer 'projection) 'clips) '() (vector) '()))))
