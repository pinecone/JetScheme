;; MultiPCM addresses below 1 MiB are fixed. The first cabinet selects one
;; 512 KiB music page above that boundary through port 0xb0 (Z80 0x098c).
(define MultiPcmSample (struct 'MultiPcmSample '(start loop length format attack decay1 decay2 release decay-level key-scale)))
(define MultiPcmVoice (struct 'MultiPcmVoice '(sample page pos step previous gain-left gain-right loop? active? env-stage env-level rate-bias)))
(define SoundQueue (struct 'SoundQueue '(ring read-index write-index engine-voice engine-mode engine-revs surface-sfx music-fade)))

(define (make-multipcm-voice sample pos step gl gr loop? active?)
  (MultiPcmVoice sample 2 pos step 0 gl gr loop? active? (if active? 'hold 'off) (if active? 1023 0) 0))

(define (read-multipcm-samples roms)
  (let ((bytes (ref (ref roms 'samples) 0)) (samples (make-vector 512 #f)))
    (define (word pos) (+ (* 256 (ref bytes pos)) (ref bytes (+ pos 1))))
    (let loop ((index 0) (pos 0))
      (when (< index 512)
        (let ((addr (+ (* 256 (word pos)) (ref bytes (+ pos 2))))
              (attack-decay (ref bytes (+ pos 8)))
              (level-decay (ref bytes (+ pos 9)))
              (key-release (ref bytes (+ pos 10))))
          (setf! samples index
                 (MultiPcmSample (modulo addr 4194304) (word (+ pos 3)) (- 65536 (word (+ pos 5)))
                                 (quotient addr 4194304) (quotient attack-decay 16) (modulo attack-decay 16)
                                 (modulo level-decay 16) (modulo key-release 16) (quotient level-decay 16)
                                 (quotient key-release 16))))
        (loop (+ index 1) (+ pos 12))))
    samples))

(define (make-sound-queue)
  (SoundQueue (make-bytevector 32 0) 0 0 0 0 0 0 #f))

(define (set-surface-sfx! queue code)
  (setf! queue 'surface-sfx code))

(define (multipcm-surface-sample-id sound-program code)
  (ref sound-program (+ 15814 (* 4 (- code 1)))))

;; 0x12124: one-byte commands, independent of the continuous engine and tire controls.
(define (enqueue-sound-command! queue command)
  (let ((idx (ref queue 'write-index)))
    (setf! (ref queue 'ring) idx (bitwise-and command 255))
    (setf! queue 'write-index (bitwise-and (+ idx 1) 31))))

;; 0x3f59b -> 0x3f8da transfers at most one byte to this seat's 0x700700.
(define (dequeue-sound-command! queue)
  (let ((index (ref queue 'read-index)))
    (and (not (= index (ref queue 'write-index)))
         (begin
           (setf! queue 'read-index (modulo (+ index 1) 32))
           (ref (ref queue 'ring) index)))))

(define (init-engine-sound! queue program car transmission)
  (setf! queue 'engine-voice (ref program (+ 74386 car)))
  (setf! queue 'engine-mode (if (zero? transmission) 16 48))
  (setf! queue 'engine-revs 1))

(define (update-engine-sound! queue revs)
  (setf! queue 'engine-revs (bitwise-and (arithmetic-shift revs -8) 255)))

(define (signed-octave value)
  (- (modulo (+ value 8) 16) 8))

;; GEW subtracts one before sign-extending OCT. Convert the 10 MHz / 224
;; chip clock to fractional source samples per 44.1 kHz frame.
(define (multipcm-step pitch)
  (let ((oct (signed-octave (- (quotient pitch 4096) 1)))
        (fns (modulo (quotient pitch 4) 1024)))
    (/ (* (+ 1024 fns) 10000000.0 (expt 2 oct)) (* 1024.0 224.0 44100.0))))

;; Key scaling uses the original OCT and FNS bit 9, not the resampled step.
(define (multipcm-rate-bias sample pitch)
  (let ((scale (ref sample 'key-scale)))
    (if (= scale 15) 0
        (+ (* 2 (+ scale (signed-octave (quotient pitch 4096))))
           (modulo (quotient pitch 2048) 2)))))

(define (multipcm-engine-step sound-program revs)
  (multipcm-step (rom-u16 sound-program (+ 14579 (* 2 (min 255 (max 0 revs)))))))

;; Register 5 bits 7..1 encode attenuation in 0.375 dB units.
(define (multipcm-gain level-register)
  (let ((tl (quotient (modulo level-register 256) 2)))
    (round (* 128 (expt 10 (/ (* -0.375 tl) 20))))))

;; 0x3756..0x37a6 subtracts the transmission byte before writing register 5.
(define (multipcm-engine-gain sound-program revs mode)
  (multipcm-gain (- (ref sound-program (+ 14323 revs)) mode)))

;; Timer A at 0x0234, divided by four by 0x3eed. One sequencer tick
;; spans 44100 * 144 * 16 * 4 / 8000000 = 31752/625 output frames.
(define sound-irq-units 7938)
(define sound-tick-seconds (/ (* 4 sound-irq-units) (* 625 44100)))

(define (start-pcm-voice! voice sample page pitch gain loop? stage)
  (setf! voice 'sample sample)
  (setf! voice 'page page)
  (setf! voice 'pos 0)
  (setf! voice 'previous 0)
  (setf! voice 'step (multipcm-step pitch))
  (setf! voice 'rate-bias (multipcm-rate-bias sample pitch))
  (setf! voice 'gain-left gain)
  (setf! voice 'gain-right gain)
  (setf! voice 'loop? loop?)
  (setf! voice 'env-stage stage)
  (setf! voice 'env-level (if (eq? stage 'attack) 351 1023))
  (setf! voice 'active? #t))

;; Tick-rate approximation of the GEW envelope. The log level spans 96 dB;
;; rates double every four indices (MAME gew.cpp, BASE_TIMES).
(define pcm-levels
  (let ((table (make-vector 1024 0)))
    (let loop ((level 0))
      (when (< level 1024)
        (setf! table level (round (* 256 (expt 10 (/ (* 4.8 (- level 1023)) 1024)))))
        (loop (+ level 1))))
    table))

(define (step-voice-envelope! voice)
  (let* ((sample (ref voice 'sample)) (stage (ref voice 'env-stage))
         (level (ref voice 'env-level)) (rate (ref sample stage))
         (bias (ref voice 'rate-bias))
         (index (cond ((zero? rate) 0) ((= rate 15) 63) (else (min 63 (+ (* 4 rate) bias)))))
         (delta (if (< index 4) 0 (/ (* 1024 sound-tick-seconds (expt 2 (/ (- index 4) 4.0))) 6.223))))
    (if (eq? stage 'attack)
        (let ((next (if (= index 63) 1023 (min 1023 (+ level delta)))))
          (setf! voice 'env-level next)
          (when (= next 1023) (setf! voice 'env-stage 'decay1)))
        (let ((next (max 0 (- level (/ delta 14.32833)))))
          (setf! voice 'env-level next)
          (when (and (eq? stage 'decay1) (< next (* 64 (- 16 (ref sample 'decay-level)))))
            (setf! voice 'env-stage 'decay2))
          (when (zero? next) (setf! voice 'active? #f))))))

(include "music.ss")

(define RaceAudio (struct 'RaceAudio '(samples voices effects music surface buffer effect-stream phase music-next?)))

(define (make-race-audio samples)
  (let* ((music (make-music-sequencer samples)) (melody (ref music 'voices))
         (voices (make-vector (+ 6 (vector-length melody)) #f)) (effects (make-note-sequencer samples 4)))
    (let loop ((index 0))
      (when (< index 2)
        (setf! voices index (make-multipcm-voice (ref samples 0) 0.0 1.0 0 0 #f #f))
        (loop (+ index 1))))
    (vector-copy! voices 2 (ref effects 'voices) 0 4)
    (vector-copy! voices 6 melody 0 (vector-length melody))
    (RaceAudio samples voices effects music 0 (make-bytevector (* 735 4) 0)
               (make-sound-stream) 0 #f)))

;; 0x12256 writes 0x700918 independently of the command ring.
(define (dispatch-sound! audio sp queue command)
  (when (ref queue 'music-fade)
    (setf! (ref audio 'music) 'fade-period (ref queue 'music-fade))
    (setf! queue 'music-fade #f))
  (when command (start-sound-command! audio sp command)))

(define (mix-race-audio! audio roms queue command)
  (let* ((sp (ref roms 'sound-program)) (samples (ref audio 'samples))
         (voices (ref audio 'voices)) (engine (ref voices 0)) (surface (ref voices 1))
         (revs (ref queue 'engine-revs)) (sfx (ref queue 'surface-sfx))
         (gain (round (* 0.8 (multipcm-engine-gain sp revs (ref queue 'engine-mode))))))
    (dispatch-sound! audio sp queue command)
    (when (and (positive? revs) (not (ref engine 'active?)))
      (start-pcm-voice! engine (ref samples (ref queue 'engine-voice)) 2 0 gain #t 'hold))
    (setf! engine 'active? (positive? revs))
    (setf! engine 'step (multipcm-engine-step sp revs))
    (setf! engine 'gain-left gain)
    (setf! engine 'gain-right gain)
    (unless (= sfx (ref audio 'surface))
      (setf! audio 'surface sfx)
      (if (zero? sfx) (setf! surface 'active? #f)
          (let ((entry (+ 15814 (* 4 (- sfx 1)))))
            (start-pcm-voice! surface (ref samples (multipcm-surface-sample-id sp sfx)) 2
                              (* 256 (ref sp (+ entry 1))) (round (* 0.22 (multipcm-gain (ref sp (+ entry 2))))) #t 'hold))))
    (mix-sound-frames! audio roms (ref audio 'buffer) 735)
    (ref audio 'buffer)))

;; The clock keeps running through silence and station changes. Render only
;; up to the first frame affected by the next tick, carrying fractional time.
(define (mix-sound-frames! audio roms buffer frames)
  (let loop ((start 0) (phase (ref audio 'phase)))
    (cond ((= start frames) (setf! audio 'phase phase))
          ((<= phase 0)
           ;; 0x3eed dispatches effects at counter 2, music at 1. The
           ;; intervening two interrupts service the other output.
           (let ((music? (ref audio 'music-next?)) (sp (ref roms 'sound-program)))
             (if music?
                 (step-music-tick! (ref audio 'music) sp (ref audio 'samples))
                 (step-effect-tick! audio sp))
             (setf! audio 'music-next? (not music?))
             (loop start (+ phase (* sound-irq-units (if music? 3 1))))))
          (else
           (let ((count (min (- frames start) (quotient (+ phase 624) 625))))
             (mix-multipcm! roms (ref audio 'voices) buffer start count)
             (loop (+ start count) (- phase (* count 625))))))))

;; Only the voice decides whether the end of a sample loops. One-shot
;; callouts also have loop addresses, often pointing at the last byte.
(define (mix-multipcm! roms voices out-bytes start-frame frames)
  (let ((banks (ref roms 'samples)) (count (vector-length voices)))
    (let loop ((frame 0) (off (* start-frame 4)))
      (when (< frame frames)
        (let sum ((index 0) (left 0.0) (right 0.0))
          (if (= index count)
              (let ((cl (min 32767 (max -32768 (truncate left)))) (cr (min 32767 (max -32768 (truncate right)))))
                (setf! out-bytes off (bitwise-and cl 255))
                (setf! out-bytes (+ off 1) (bitwise-and (arithmetic-shift cl -8) 255))
                (setf! out-bytes (+ off 2) (bitwise-and cr 255))
                (setf! out-bytes (+ off 3) (bitwise-and (arithmetic-shift cr -8) 255)))
              (let ((voice (ref voices index)))
                (if (not (and voice (ref voice 'active?)))
                    (sum (+ index 1) left right)
                    (let* ((sample (ref voice 'sample)) (pos (ref voice 'pos))
                           (ipos (floor pos)) (fraction (- pos ipos))
                           (addr (+ (ref sample 'start) ipos))
                           (physical (if (< addr 1048576) addr
                                         (+ (* (ref voice 'page) 524288) (bitwise-and addr 524287))))
                           (raw (rom-i8 (ref banks (arithmetic-shift physical -21)) (bitwise-and physical 2097151)))
                           (previous (ref voice 'previous))
                           (linear (+ previous (* (- raw previous) fraction)))
                           (value (* linear (ref pcm-levels (floor (ref voice 'env-level))) 0.001953125))
                           (step (ref voice 'step))
                           (next (+ pos step)) (end (ref sample 'length)))
                      ;; Latch before wrapping, even when a one-byte loop returns to the same index.
                      (when (>= (+ fraction step) 1.0)
                        (setf! voice 'previous raw))
                      (cond ((< next end) (setf! voice 'pos next))
                            ((and (ref voice 'loop?) (< (ref sample 'loop) end))
                             (let* ((start (ref sample 'loop)) (span (- end start)) (over (- next end)))
                               (setf! voice 'pos (+ start (- over (* span (floor (/ over span))))))))
                            (else (setf! voice 'active? #f)))
                      (sum (+ index 1) (+ left (* value (ref voice 'gain-left)))
                           (+ right (* value (ref voice 'gain-right)))))))))
        (loop (+ frame 1) (+ off 4))))))
