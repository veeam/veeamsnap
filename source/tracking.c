// Copyright (c) Veeam Software Group GmbH

#include "stdafx.h"
#include "tracking.h"

#include "tracker.h"
#include "tracker_queue.h"
#include "snapdata_collect.h"
#include "blk_util.h"
#include "blk_direct.h"
#include "defer_io.h"
#include "cbt_persistent.h"

#define SECTION "tracking  "
#include "log_format.h"

static atomic_t tracking_refcnt = ATOMIC_INIT(1);

static inline void tracking_fail(struct bio* bio)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(4,3,0)
    bio_endio(bio, -EAGAIN);
#else
#ifdef BLK_STS_OK
    bio->bi_status = BLK_STS_AGAIN;
#else
    bio->bi_error = -EAGAIN;
#endif
    bio_endio(bio);
#endif
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(4,4,0)
static inline void tracking_original_make_request(tracker_disk_t* tr_disk, struct request_queue *q, struct bio *bio)
{
    make_request_fn* fn = tracker_disk_get_original_make_request(tr_disk);

    if (!fn) {
        log_err("Invalid original bio processing function");
        bio_io_error(bio);
    }

    fn(q, bio);
}
#else
#ifdef VEEAMSNAP_VOID_SUBMIT_BIO
static inline void tracking_original_make_request(tracker_disk_t* tr_disk, struct bio* bio)
#else
static inline blk_qc_t tracking_original_make_request(tracker_disk_t* tr_disk, struct bio *bio)
#endif
{
    make_request_fn* fn = tracker_disk_get_original_make_request(tr_disk);

    if (!fn) {
        log_err("Invalid original bio processing function");
        bio_io_error(bio);
#ifdef VEEAMSNAP_VOID_SUBMIT_BIO
        return;
#else
        return BLK_QC_T_NONE;
#endif
    }
#ifdef VEEAMSNAP_VOID_SUBMIT_BIO
    fn(bio);
#elif defined(VEEAMSNAP_DISK_SUBMIT_BIO)
    return fn(bio);
#else
    return fn(tr_disk->queue, bio);
#endif
}
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(4,4,0)

#ifdef HAVE_MAKE_REQUEST_INT
int tracking_make_request(struct request_queue *q, struct bio *bio)
{
#else
void tracking_make_request(struct request_queue *q, struct bio *bio)
{
#endif

#elif defined(VEEAMSNAP_VOID_SUBMIT_BIO)
void tracking_make_request(struct bio* bio)
{
#elif defined(VEEAMSNAP_DISK_SUBMIT_BIO)
blk_qc_t tracking_make_request(struct bio *bio )
{
    blk_qc_t result = BLK_QC_T_NONE;
#else
blk_qc_t tracking_make_request( struct request_queue *q, struct bio *bio )
{
    blk_qc_t result = BLK_QC_T_NONE;
#endif

    sector_t bi_sector;
    unsigned int bi_size;
    tracker_disk_t* tr_disk = NULL;
    snapdata_collector_t* collector = NULL;
    tracker_t* tracker = NULL;

    if (WARN(!atomic_inc_not_zero(&tracking_refcnt), "Tracking is done\n")) {
        tracking_fail(bio);

#if  LINUX_VERSION_CODE < KERNEL_VERSION(4,4,0)

#ifdef HAVE_MAKE_REQUEST_INT
        return -EAGAIN;
#endif

#elif defined(VEEAMSNAP_VOID_SUBMIT_BIO)
        return;
#else
        return result;
#endif
    }

    bio_get(bio);

#if defined(VEEAMSNAP_DISK_SUBMIT_BIO)

#ifdef VEEAMSNAP_BDEV_BIO
    if (WARN(SUCCESS != tracker_disk_find(bio->bi_bdev->bd_disk, &tr_disk), "Cannot find the tracker disk\n"))
#else
    if (WARN(SUCCESS != tracker_disk_find(bio->bi_disk, &tr_disk), "Cannot find the tracker disk\n"))
#endif

#else
    if (WARN(SUCCESS != tracker_disk_find(q, &tr_disk), "Cannot find the tracker disk\n"))
#endif
        tracking_fail(bio);
    else
    {
#ifndef REQ_OP_BITS
        if ( bio->bi_rw & WRITE ){// only write request processed
#else
        if ( op_is_write( bio_op( bio ) ) ){// only write request processed
#endif
#if defined(VEEAMSNAP_DISK_SUBMIT_BIO)
            if (SUCCESS == snapdata_collect_Find( bio, &collector ))
#else
            if (SUCCESS == snapdata_collect_Find( bio, tr_disk->queue, &collector ))
#endif
                snapdata_collect_Process( collector, bio );
        }

        bi_sector = bio_bi_sector( bio );
        bi_size = bio_bi_size(bio);
#ifdef VEEAMSNAP_BDEV_BIO
        if (SUCCESS == tracker_find_by_bdev(bio->bi_bdev, &tracker)){
#else
        if (SUCCESS == tracker_find_by_queue_and_sector( tr_disk, bi_sector, &tracker )){
#endif
            sector_t sectStart = (bi_sector - blk_dev_get_start_sect( tracker->target_dev ));
            sector_t sectCount = sector_from_size( bi_size );

            if ((bio->bi_end_io != blk_direct_bio_endio) &&
                (bio->bi_end_io != blk_redirect_bio_endio) &&
                (bio->bi_end_io != blk_deferred_bio_endio))
            {
                bool do_lowlevel = true;

                if ((sectStart + sectCount) > blk_dev_get_capacity( tracker->target_dev ))
                    sectCount -= ((sectStart + sectCount) - blk_dev_get_capacity( tracker->target_dev ));


                if (tracker->is_unfreezable)
                    down_read(&tracker->unfreezable_lock);

                if (atomic_read( &tracker->is_captured ))
                {
                    if (bio_is_zeroing( bio ) && (sectCount > get_discard_fail_limit())){
                        //the amount of data to copy on write is too large
                        log_err_format( "Unable to process the data zeroing request for %lld bytes on device [%d:%d]",
                            (long long)(sectCount << SECTOR_SHIFT),
                            MAJOR( tracker->original_dev_id ), MINOR( tracker->original_dev_id ) );
                        snapstore_device_set_corrupted( tracker->defer_io->snapstore_device, -EPERM );
                    }
                    else
                    {// do copy-on-write
#if defined(VEEAMSNAP_DISK_SUBMIT_BIO)
                        int res = defer_io_redirect_bio( tracker->defer_io, bio, sectStart, sectCount,
                                        tracker_disk_get_original_make_request(tr_disk), tracker );
#else
                        int res = defer_io_redirect_bio( tracker->defer_io, bio, sectStart, sectCount,
                                        q, tracker_disk_get_original_make_request(tr_disk), tracker );
#endif
                        if (SUCCESS == res)
                            do_lowlevel = false;
                    }
                }

                if (tracker->is_unfreezable)
                    up_read(&tracker->unfreezable_lock);

                if (do_lowlevel){
                    bool cbt_locked = false;

                    if (tracker && bio_affects_snapshot( bio )){
                        cbt_locked = tracker_cbt_bitmap_lock( tracker );
                        if (cbt_locked)
                            tracker_cbt_bitmap_set( tracker, sectStart, sectCount );
                        //tracker_CbtBitmapUnlock( tracker );
                    }

#if LINUX_VERSION_CODE < KERNEL_VERSION(4,4,0)
                    tracking_original_make_request(tr_disk, q, bio);
#elif defined(VEEAMSNAP_VOID_SUBMIT_BIO)
                    tracking_original_make_request(tr_disk, bio);
#else
                    result = tracking_original_make_request(tr_disk, bio);
#endif
                    if (cbt_locked)
                        tracker_cbt_bitmap_unlock( tracker );
                }
            }
            else
            {
                bool cbt_locked = false;

                if (tracker && bio_affects_snapshot( bio )){
                    cbt_locked = tracker_cbt_bitmap_lock( tracker );
                    if (cbt_locked)
                        tracker_cbt_bitmap_set( tracker, sectStart, sectCount );
                }
#if LINUX_VERSION_CODE < KERNEL_VERSION(4,4,0)
                tracking_original_make_request(tr_disk, q, bio);
#elif defined(VEEAMSNAP_VOID_SUBMIT_BIO)
                tracking_original_make_request(tr_disk, bio);
#else
                result = tracking_original_make_request(tr_disk, bio);
#endif
                if (cbt_locked)
                    tracker_cbt_bitmap_unlock( tracker );
            }
        }else{
#if LINUX_VERSION_CODE < KERNEL_VERSION(4,4,0)
            tracking_original_make_request(tr_disk, q, bio);
#elif defined(VEEAMSNAP_VOID_SUBMIT_BIO)
            tracking_original_make_request(tr_disk, bio);
#else
            result = tracking_original_make_request(tr_disk, bio);
#endif
        }
    }

    bio_put(bio);

    WARN_ON(atomic_dec_return(&tracking_refcnt) < 0);

#if  LINUX_VERSION_CODE < KERNEL_VERSION(4,4,0)

#ifdef HAVE_MAKE_REQUEST_INT
    return 0;
#endif

#elif defined(VEEAMSNAP_VOID_SUBMIT_BIO)
    return;
#else
    return result;
#endif
}


int tracking_add(dev_t dev_id, unsigned int cbt_block_size_degree, unsigned long long snapshot_id)
{
    int result = SUCCESS;
    tracker_t* tracker = NULL;

    log_tr_format( "Adding device [%d:%d] under tracking", MAJOR(dev_id), MINOR(dev_id) );

    result = tracker_find_by_dev_id( dev_id, &tracker );
    if (SUCCESS == result){
        log_tr_format( "Device [%d:%d] is already tracked", MAJOR( dev_id ), MINOR( dev_id ) );

        if ((snapshot_id != 0ull) && (tracker->snapshot_id == 0ull))
            tracker->snapshot_id = snapshot_id;

        if (NULL == tracker->cbt_map){
            cbt_map_t* cbt_map = cbt_map_create((cbt_block_size_degree-SECTOR_SHIFT), blk_dev_get_capacity(tracker->target_dev));
            if (cbt_map == NULL){
                result = -ENOMEM;
            }
            else{
                tracker->cbt_map = cbt_map_get_resource(cbt_map);
#ifdef PERSISTENT_CBT
                cbt_persistent_register(tracker->original_dev_id, tracker->cbt_map);
#endif
                result = -EALREADY;
            }
        }
        else{
            bool reset_needed = false;
            if (!tracker->cbt_map->active){
                reset_needed = true;
                log_warn( "Nonactive CBT table detected. CBT fault" );
            }

            if (tracker->cbt_map->device_capacity != blk_dev_get_capacity( tracker->target_dev )){
                reset_needed = true;
                log_warn( "Device resize detected. CBT fault" );
            }

            if (reset_needed)
            {
                result = tracker_remove( tracker );
                if (SUCCESS != result){
                    log_err_d( "Failed to remove tracker. errno=", result );
                }
                else{
                    result = tracker_create(snapshot_id, dev_id, cbt_block_size_degree, NULL, &tracker);
                    if (SUCCESS != result){
                        log_err_d( "Failed to create tracker. errno=", result );
                    }
                }
            }
            if (result == SUCCESS)
                result = -EALREADY;
        }
    }
    else if (-ENODATA == result)
    {
        struct block_device* target_dev = NULL;
        tracker_disk_t* tr_disk = NULL;

        do {//check space already under tracking
            sector_t sectStart;
            sector_t sectEnd;

            result = blk_dev_open(dev_id, &target_dev);
            if (result != SUCCESS)
                break;

            sectStart = blk_dev_get_start_sect(target_dev);
            sectEnd = blk_dev_get_capacity(target_dev) + sectStart;
#if defined(VEEAMSNAP_DISK_SUBMIT_BIO)
            if (SUCCESS == tracker_disk_find_and_get(target_dev->bd_disk, &tr_disk))
#else
            if (SUCCESS == tracker_disk_find_and_get(target_dev->bd_disk->queue, &tr_disk))
#endif
            {
                tracker_t* old_tracker = NULL;

                if (SUCCESS == tracker_find_intersection(tr_disk, sectStart, sectEnd, &old_tracker)){
                    log_warn_format("Removing the device [%d:%d] from tracking",
                        MAJOR(old_tracker->original_dev_id), MINOR(old_tracker->original_dev_id));

                    result = tracker_remove(old_tracker);
                    if (SUCCESS != result){
                        log_err_d("Failed to remove the old tracker. errno=", result);
                        tracker_disk_put(tr_disk);
                        break;
                    }
                }
                tracker_disk_put(tr_disk);
            }

            result = tracker_create(snapshot_id, dev_id, cbt_block_size_degree, NULL, &tracker);
            if (SUCCESS != result)
                log_err_d("Failed to create tracker. errno=", result);
        } while (false);

        if (target_dev)
            blk_dev_close(target_dev);
    }
    else
        log_err_format( "Unable to add device [%d:%d] under tracking: invalid trackers container. errno=%d",
            MAJOR( dev_id ), MINOR( dev_id ), result );


    return result;
}


int tracking_remove( dev_t dev_id )
{
    int result = SUCCESS;
    tracker_t* tracker = NULL;

    log_tr_format( "Removing device [%d:%d] from tracking", MAJOR(dev_id), MINOR(dev_id) );

    result = tracker_find_by_dev_id(dev_id, &tracker);
    if ( SUCCESS == result ){
        if ((tracker) && (tracker->snapshot_id == 0ull)){
            result = tracker_remove( tracker );
            if (SUCCESS == result)
                tracker = NULL;
            else
                log_err_d("Unable to remove device from tracking: failed to remove tracker. errno=", result);
        }
        else{
            log_err_format("Unable to remove device from tracking: snapshot [0x%llx] is created ", tracker->snapshot_id);
            result = -EBUSY;
        }
    }else if (-ENODATA == result)
        log_err_format( "Unable to remove device [%d:%d] from tracking: tracker not found", MAJOR(dev_id), MINOR(dev_id) );
    else
        log_err_format( "Unable to remove device [%d:%d] from tracking: invalid trackers container. errno=",
            MAJOR( dev_id ), MINOR( dev_id ), result );

#ifdef PERSISTENT_CBT
    cbt_persistent_unregister(dev_id);
#endif

    return result;
}


int tracking_collect( int max_count, struct cbt_info_s* p_cbt_info, int* p_count )
{
    int res = tracker_enum_cbt_info( max_count, p_cbt_info, p_count );

    if (res == SUCCESS){
        log_tr_format("%d devices found under tracking", *p_count);
        //if ((p_cbt_info != NULL) && (*p_count < 8)){
        //    size_t inx;
        //    for (inx = 0; inx < *p_count; ++inx){
        //        log_tr_format("\tdevice [%d:%d], snapshot number %d, cbt map size %d bytes",
        //            p_cbt_info[inx].dev_id.major, p_cbt_info[inx].dev_id.minor, p_cbt_info[inx].snap_number, p_cbt_info[inx].cbt_map_size);
        //    }
        //}
    }
    else if (res == -ENODATA){
        log_tr( "There are no devices under tracking" );
        *p_count = 0;
        res = SUCCESS;
    }else
        log_err_d( "Failed to collect devices under tracking. errno=", res );

    return res;
}


int tracking_read_cbt_bitmap( dev_t dev_id, unsigned int offset, size_t length, void __user* user_buff )
{
    int result = SUCCESS;
    tracker_t* tracker = NULL;

    result = tracker_find_by_dev_id(dev_id, &tracker);
    if ( SUCCESS == result ){
        if (atomic_read( &tracker->is_captured )){
            result = cbt_map_read_to_user( tracker->cbt_map, user_buff, offset, length );
        }
        else{
            log_err_format( "Unable to read CBT bitmap for device [%d:%d]: device is not captured by snapshot", MAJOR(dev_id), MINOR(dev_id) );
            result = -EPERM;
        }
    }else if (-ENODATA == result)
        log_err_format( "Unable to read CBT bitmap for device [%d:%d]: device not found", MAJOR( dev_id ), MINOR( dev_id ) );
    else
        log_err_d( "Failed to find devices under tracking. errno=", result );

    return result;
}

int tracking_get_block_size( dev_t dev_id, unsigned int* p_block_size )
{
    int result = SUCCESS;
    tracker_t* tracker = NULL;

    result = tracker_find_by_dev_id(dev_id, &tracker);
    if ( SUCCESS == result ){
        if (tracker->cbt_map != NULL){
            *p_block_size = 1u << (tracker->cbt_map->sect_in_block_degree + SECTOR_SHIFT);
            log_tr_format( "CBT block size for device [%d:%d]: %u bytes, CBT map size %zu blocks, device capacity %llu sectors",
                MAJOR( dev_id ), MINOR( dev_id ), *p_block_size, tracker->cbt_map->map_size,
                (unsigned long long)tracker->cbt_map->device_capacity );
        }
        else{
            log_err_format( "Unable to get CBT block size for device [%d:%d]: CBT map is not allocated", MAJOR(dev_id), MINOR(dev_id) );
            result = -ENODATA;
        }
    }else if (-ENODATA == result)
        log_err_format( "Unable to get CBT block size for device [%d:%d]: device not found", MAJOR( dev_id ), MINOR( dev_id ) );
    else
        log_err_d( "Failed to find devices under tracking. errno=", result );

    return result;
}

void tracking_done(void)
{
    int cnt = 120;
    signed long timeout = HZ;

    if (WARN(atomic_dec_return(&tracking_refcnt) < 0, "Invalid tracking reference counter value\n"))
        return;

    while (atomic_read(&tracking_refcnt) > 0) {
        if ((timeout = schedule_timeout(timeout)))
            continue;

        timeout = HZ;
        if (WARN(cnt-- == 0, "Timeout for waiting for the completion of I/O operations.\n")) {
            log_err("Timeout for waiting for the completion of I/O operations.");
            return;
        }
    }
}
