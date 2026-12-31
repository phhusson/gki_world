/*
 * Copyright (C) ST-Ericsson SA 2010
 * Author: Pierre Peiffer <pierre.peiffer@stericsson.com> for ST-Ericsson.
 * License terms: GNU General Public License (GPL), version 2.
 */

/** \file cmld.c
 *
 * Nomadik Multiprocessing Framework Linux Driver
 *
 */

#include <linux/cdev.h>
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <cm/inc/cm_def.h>
#include <cm/engine/api/cm_engine.h>
#include <cm/engine/api/control/irq_engine.h>

#include "u8500_cm_regs.h"
#include "osal-kernel.h"
#include "cmld.h"
#include "cmioctl.h"
#include "cm_debug.h"
#include "cm_service.h"
#include "cm_dma.h"

#define CMDRIVER_PATCH_VERSION 122
#define O_FLUSH 0x1000000

static int cmld_major;
static struct cdev cmld_cdev;
static struct class *cmld_class;
const char *cmld_devname[] = CMLD_DEV_NAME;
static struct device *cmld_dev[ARRAY_SIZE(cmld_devname)];

/* List of per process structure (struct cm_process_priv list) */
LIST_HEAD(process_list);
static DEFINE_MUTEX(process_lock); /* lock used to protect previous list */
/* List of per channel structure (struct cm_channel_priv list).
   A channel == One file descriptor */
LIST_HEAD(channel_list);
static DEFINE_MUTEX(channel_lock); /* lock used to protect previous list */

#if 0
/* Debugfs support */
bool cmld_user_has_debugfs = false;
pid_t cmld_dump_ongoing = 0;
module_param(cmld_dump_ongoing, uint, S_IWUSR|S_IRUGO);
static DECLARE_WAIT_QUEUE_HEAD(dump_waitq);
#endif

static inline struct cm_process_priv *getProcessPriv(void)
{
	struct list_head* head;
	struct cm_process_priv *entry;

	mutex_lock(&process_lock);

	/* Look for an entry for the calling process */
	list_for_each(head, &process_list) {
		entry = list_entry(head, struct cm_process_priv, entry);
		if (entry->pid == current->tgid) {
			kref_get(&entry->ref);
			goto out;
		}
	}
	mutex_unlock(&process_lock);

	/* Allocate, init and register a new one otherwise */
	entry = OSAL_Alloc(sizeof(*entry));
	if (entry == NULL)
		return ERR_PTR(-ENOMEM);

	/* init host2mpcLock */
	mutex_init(&entry->host2mpcLock);

	INIT_LIST_HEAD(&entry->memAreaDescList);
	kref_init(&entry->ref);
	mutex_init(&entry->mutex);

	entry->pid = current->tgid;
	mutex_lock(&process_lock);
	list_add(&entry->entry, &process_list);
	cm_debug_proc_init(entry);
out:
	mutex_unlock(&process_lock);
	return entry;
}

/* Free all messages */
static inline void freeMessages(struct cm_channel_priv* channelPriv)
{
	struct osal_msg *this, *next;
	int warn = 0;

	spin_lock_bh(&channelPriv->bh_lock);
	list_for_each_entry_safe(this, next, &channelPriv->messageQueue, msg_entry) {
		list_del(&this->msg_entry);
		kfree(this);
		warn = 1;
	}
	spin_unlock_bh(&channelPriv->bh_lock);
	if (warn)
		pr_err("[CM - PID=%d]: Some remaining"
		       " message(s) freed\n", current->tgid);
}

/* Free all pending memory areas and relative descriptors  */
static inline void freeMemHandles(struct cm_process_priv* processPriv)
{
	struct list_head* head, *next;
	int warn = 0;
			
	list_for_each_safe(head, next, &processPriv->memAreaDescList) {
		struct memAreaDesc_t* curr;
		int err;
		curr = list_entry(head, struct memAreaDesc_t, list);
		err=CM_ENGINE_FreeMpcMemory(curr->handle);
		if (err)
			pr_err("[CM - PID=%d]: Error (%d) freeing remaining memory area "
			       "handle\n", current->tgid, err);
		list_del(head);
		OSAL_Free(curr);
		warn = 1;
	}
	if (warn) {
		pr_err("[CM - PID=%d]: Some remaining memory area "
		       "handle(s) freed\n", current->tgid);
		warn = 0;
	}
}

/* Free any skeleton, called when freeing the process entry */
static inline void freeSkelList(struct list_head* skelList)
{
	struct list_head* head, *next;
	int warn = 0;

	/* No lock held, we know that we are the only and the last user
	   of the list */
	list_for_each_safe(head, next, skelList) {
		t_skelwrapper* curr;
		curr = list_entry(head, t_skelwrapper, entry);
		list_del(head);
		OSAL_Free(curr);
		warn = 1;
	}
	if (warn)
		pr_err("[CM - PID=%d]: Some remaining skeleton "
		       "wrapper(s) freed\n", current->tgid);
}

/* Free any remaining channels belonging to this process */
/* Called _only_ when freeing the process entry, once the network constructed by
   this process has been destroyed.
   See cmld_release() to see why there can be some remaining non-freed channels */
static inline void freeChannels(struct cm_process_priv* processPriv)
{
	struct list_head* head, *next;
	int warn = 0;

	mutex_lock(&channel_lock);
	list_for_each_safe(head, next, &channel_list) {
		struct cm_channel_priv *channelPriv;
		channelPriv = list_entry(head, struct cm_channel_priv, entry);
		/* Only channels belonging to this process are concerned */
		if (channelPriv->proc == processPriv) {
			tasklet_disable(&cmld_service_tasklet);
			list_del(&channelPriv->entry);
			tasklet_enable(&cmld_service_tasklet);

			/* Free all remaining messages if any
			   (normally none, but double check) */
			freeMessages(channelPriv);

			/* Free any pending skeleton wrapper */
			/* Here it's safe, we know that all bindings have been undone */
			freeSkelList(&channelPriv->skelList);

			/* Free the per-channel descriptor */
			OSAL_Free(channelPriv);
			warn = 1;
		}
	}
	mutex_unlock(&channel_lock);

	if (warn)
		pr_err("[CM - PID=%d]: Some remaining channel entries "
		       "freed\n", current->tgid);
}

/* Free the process priv structure and all related stuff */
/* Called only when the last ref to this structure is released */
static void freeProcessPriv(struct kref *ref)
{
	struct cm_process_priv *entry = container_of(ref, struct cm_process_priv, ref);
	t_nmf_error err;

	mutex_lock(&process_lock);
	list_del(&entry->entry);
	mutex_unlock(&process_lock);

	/* Destroy all remaining components */
	err=CM_ENGINE_FlushComponents(entry->pid);
	if (err != NMF_OK)
		pr_err("[CM - PID=%d]: Error while flushing some remaining"
		       " components: error=%d\n", current->tgid, err);

	freeChannels(entry);

	/* Free any pending memory areas and relative descriptors */
	freeMemHandles(entry);

	/* Destroy all remaining domains */
	err=CM_ENGINE_FlushMemoryDomains(entry->pid);
	if (err != NMF_OK)
		pr_err("[CM - PID=%d]: Error while flushing some remaining"
		       " domains: error=%d\n", current->tgid, err);

#if 0
	debugfs_remove_recursive(entry->dir);
	if (cmld_dump_ongoing == entry->pid) {
		cmld_dump_ongoing = 0;
		wake_up(&dump_waitq);
	}
#endif

	/* Free the per-process descriptor */
	OSAL_Free(entry);
}

/** Reads Component Manager messages destinated to this process.
 * The message is composed by three fields:
 * 1) mpc2host handle (distinguishes interfaces)
 * 2) methodIndex (distinguishes interface's methods)
 * 3) Variable length parameters (method's parameters values)
 *
 * \note cfr GetEvent()
 * \return POSIX error code
 */
static ssize_t cmld_channel_read(struct file *file, char *buf, size_t count, loff_t *ppos)
{
	int err = 0;
	struct cm_channel_priv* channelPriv = file->private_data;
	int msgSize = 0;
	struct list_head* messageQueue;
	struct osal_msg* msg;
	t_os_message *os_msg = (t_os_message *)buf;
	int block = !(file->f_flags & O_NONBLOCK);

	messageQueue = &channelPriv->messageQueue;
 
	if (mutex_lock_killable(&channelPriv->msgQueueLock))
		return -ERESTARTSYS;

wait:
	while (list_empty(messageQueue)) {
		mutex_unlock(&channelPriv->msgQueueLock);
		if (block == 0)
			return -EAGAIN;
		/* Wait until there is a message to ferry up */
		if (wait_event_interruptible(channelPriv->waitq, ((!list_empty(messageQueue)) || (file->f_flags & O_FLUSH))))
			return -ERESTARTSYS;
		if (file->f_flags & O_FLUSH) {
			file->f_flags &= ~O_FLUSH;
			return 0;
		}
		if (mutex_lock_killable(&channelPriv->msgQueueLock))
			return -ERESTARTSYS;
	}

	/* Pick up the first message from the queue, making sure that the
	 * hwsem tasklet does not wreak havoc the queue in the meantime
	 */
	spin_lock_bh(&channelPriv->bh_lock);
	msg = list_first_entry(messageQueue, struct osal_msg, msg_entry);
	list_del(&msg->msg_entry);
	spin_unlock_bh(&channelPriv->bh_lock);

	switch (msg->msg_type) {
	case MSG_INTERFACE: {

		/* Check if enough space is available */
		msgSize = sizeof(msg->msg_type) + msg->d.itf.ptrSize + sizeof(os_msg->data.itf) - sizeof(os_msg->data.itf.params) ;
		if (msgSize > count) {
			mutex_unlock(&channelPriv->msgQueueLock);
			pr_err("CM: message size bigger than buffer size silently ignored!\n");
			err = -EMSGSIZE;
			goto out;
		}

		/* Copy to user message type */
		err = put_user(msg->msg_type, &os_msg->type);
		if (err) goto ack_evt;
	
		/* Copy to user the t_nmf_mpc2host_handle */
		err = put_user(msg->d.itf.skelwrap->upperLayerThis, &os_msg->data.itf.THIS);
		if (err) goto ack_evt;

		/* The methodIndex  */
		err = put_user(msg->d.itf.methodIdx, &os_msg->data.itf.methodIndex);
		if (err) goto ack_evt;

		/* And the parameters */
		err = copy_to_user(os_msg->data.itf.params, msg->d.itf.anyPtr, msg->d.itf.ptrSize);
	
		ack_evt:
		/* This call is void */
		/* Note: that we cannot release the lock before having called this function
		   as acknowledgements MUST be executed in the same order as their
		   respective messages have arrived! */
		CM_ENGINE_AcknowledgeEvent(msg->d.itf.skelwrap->mpc2hostId);

		mutex_unlock(&channelPriv->msgQueueLock);
		break;
	}
	case MSG_SERVICE: {
		mutex_unlock(&channelPriv->msgQueueLock);
		msgSize = sizeof(msg->msg_type) + sizeof(msg->d.srv.srvType)
			+ sizeof(msg->d.srv.srvData);
		if (count < msgSize) {
			pr_err("CM: service message size bigger than buffer size - silently ignored!\n");
			err = -EMSGSIZE;
		}

		/* Copy to user message type */
		err = put_user(msg->msg_type, &os_msg->type);
		if (err) goto out;
		err = copy_to_user(&os_msg->data.srv, &msg->d.srv,
				   sizeof(msg->d.srv.srvType) + sizeof(msg->d.srv.srvData));
		break;
	}
	default:
		mutex_unlock(&channelPriv->msgQueueLock);
		pr_err("CM: invalid message type %d discarded\n", msg->msg_type);
		goto wait;
	}
out:
	/* Destroy the message */
	kfree(msg);

	return err ? err : msgSize;
}

/** Part of driver's release method. (ie userspace close())
 * It wakes up all waiter.
 *
 * \return POSIX error code
 */
static int cmld_channel_flush(struct file *file, fl_owner_t id)
{
	struct cm_channel_priv* channelPriv = file->private_data;
	/*
	 * Protect against flush called at fork(): we don't want to generate
	 * flush messages when called from child processes
	 */
	if (current->tgid == channelPriv->proc->pid) {
		file->f_flags |= O_FLUSH;
		wake_up(&channelPriv->waitq);
	}
	return 0;
}

static long cmld_channel_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct cm_channel_priv *channelPriv = file->private_data;
#if 0
	if (wait_event_interruptible(dump_waitq, (!cmld_dump_ongoing)))
		return -ERESTARTSYS;
#endif

	switch(cmd) {
		/*
		 * All channel CM SYSCALL
		 */
	case CM_BINDCOMPONENTTOCMCORE:
		return cmld_BindComponentToCMCore(channelPriv, (CM_BindComponentToCMCore_t *)arg);
	case CM_FLUSHCHANNEL:
		return cmld_channel_flush(file, 0);
	default:
		pr_err("CM(%s): unsupported command %i\n", __func__, cmd);
		return -EINVAL;
	}
	return 0;
}

static long cmld_control_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct cm_process_priv* procPriv = file->private_data;
#if 0
	if (cmd == CM_PRIV_DEBUGFS_DUMP_DONE) {
		cmld_dump_ongoing = 0;
		wake_up(&dump_waitq);
		return 0;
	} else if (wait_event_interruptible(dump_waitq, (!cmld_dump_ongoing)))
		return -ERESTARTSYS;
#endif

	switch(cmd) {
		/*
		 * All wrapped CM SYSCALL
		 */
	case CM_INSTANTIATECOMPONENT:
		return cmld_InstantiateComponent(procPriv,
						 (CM_InstantiateComponent_t *)arg);

	case CM_BINDCOMPONENTFROMCMCORE:
		return cmld_BindComponentFromCMCore(procPriv,
						    (CM_BindComponentFromCMCore_t *)arg);

	case CM_UNBINDCOMPONENTFROMCMCORE:
		return cmld_UnbindComponentFromCMCore((CM_UnbindComponentFromCMCore_t *)arg);

	case CM_UNBINDCOMPONENTTOCMCORE:
		return cmld_UnbindComponentToCMCore(procPriv, (CM_UnbindComponentToCMCore_t *)arg);

	case CM_BINDCOMPONENTASYNCHRONOUS:
		return cmld_BindComponentAsynchronous(procPriv, (CM_BindComponentAsynchronous_t *)arg);

	case CM_UNBINDCOMPONENTASYNCHRONOUS:
		return cmld_UnbindComponentAsynchronous(procPriv, (CM_UnbindComponentAsynchronous_t *)arg);

	case CM_BINDCOMPONENT:
		return cmld_BindComponent(procPriv, (CM_BindComponent_t *)arg);

	case CM_UNBINDCOMPONENT:
		return cmld_UnbindComponent(procPriv, (CM_UnbindComponent_t *)arg);

	case CM_BINDCOMPONENTTOVOID:
		return cmld_BindComponentToVoid(procPriv, (CM_BindComponentToVoid_t *)arg);

	case CM_DESTROYCOMPONENT:
		return cmld_DestroyComponent(procPriv, (CM_DestroyComponent_t *)arg);

	case CM_CREATEMEMORYDOMAIN:
		return cmld_CreateMemoryDomain(procPriv, (CM_CreateMemoryDomain_t *)arg);

	case CM_CREATEMEMORYDOMAINSCRATCH:
		return cmld_CreateMemoryDomainScratch(procPriv, (CM_CreateMemoryDomainScratch_t *)arg);

	case CM_DESTROYMEMORYDOMAIN:
		return cmld_DestroyMemoryDomain((CM_DestroyMemoryDomain_t *)arg);

	case CM_GETDOMAINCOREID:
		return cmld_GetDomainCoreId((CM_GetDomainCoreId_t *)arg);

	case CM_ALLOCMPCMEMORY:
		return cmld_AllocMpcMemory(procPriv, (CM_AllocMpcMemory_t *)arg);

	case CM_FREEMPCMEMORY:
		return cmld_FreeMpcMemory(procPriv, (CM_FreeMpcMemory_t *)arg);

	case CM_GETMPCMEMORYSTATUS:
		return cmld_GetMpcMemoryStatus((CM_GetMpcMemoryStatus_t *)arg);

	case CM_STARTCOMPONENT:
		return cmld_StartComponent(procPriv, (CM_StartComponent_t *)arg);

	case CM_STOPCOMPONENT:
		return cmld_StopComponent(procPriv, (CM_StopComponent_t *)arg);

	case CM_GETMPCLOADCOUNTER:
		return cmld_GetMpcLoadCounter((CM_GetMpcLoadCounter_t *)arg);

	case CM_GETCOMPONENTDESCRIPTION:
		return cmld_GetComponentDescription(procPriv, (CM_GetComponentDescription_t *)arg);

	case CM_GETCOMPONENTLISTHEADER:
		return cmld_GetComponentListHeader(procPriv, (CM_GetComponentListHeader_t *)arg);

	case CM_GETCOMPONENTLISTNEXT:
		return cmld_GetComponentListNext(procPriv, (CM_GetComponentListNext_t *)arg);

	case CM_GETCOMPONENTREQUIREDINTERFACENUMBER:
		return cmld_GetComponentRequiredInterfaceNumber(procPriv,
								(CM_GetComponentRequiredInterfaceNumber_t *)arg);

	case CM_GETCOMPONENTREQUIREDINTERFACE:
		return cmld_GetComponentRequiredInterface(procPriv,
							  (CM_GetComponentRequiredInterface_t *)arg);

	case CM_GETCOMPONENTREQUIREDINTERFACEBINDING:
		return cmld_GetComponentRequiredInterfaceBinding(procPriv,
								 (CM_GetComponentRequiredInterfaceBinding_t *)arg);

	case CM_GETCOMPONENTPROVIDEDINTERFACENUMBER:
		return cmld_GetComponentProvidedInterfaceNumber(procPriv,
								(CM_GetComponentProvidedInterfaceNumber_t *)arg);

	case CM_GETCOMPONENTPROVIDEDINTERFACE:
		return cmld_GetComponentProvidedInterface(procPriv,
							  (CM_GetComponentProvidedInterface_t *)arg);

	case CM_GETCOMPONENTPROPERTYNUMBER:
		return cmld_GetComponentPropertyNumber(procPriv,
						       (CM_GetComponentPropertyNumber_t *)arg);

	case CM_GETCOMPONENTPROPERTYNAME:
		return cmld_GetComponentPropertyName(procPriv,
						     (CM_GetComponentPropertyName_t *)arg);

	case CM_GETCOMPONENTPROPERTYVALUE:
		return cmld_GetComponentPropertyValue(procPriv,
						      (CM_GetComponentPropertyValue_t *)arg);

	case CM_READCOMPONENTATTRIBUTE:
		return cmld_ReadComponentAttribute(procPriv,
						   (CM_ReadComponentAttribute_t *)arg);

	case CM_GETEXECUTIVEENGINEHANDLE:
		return cmld_GetExecutiveEngineHandle(procPriv,
						     (CM_GetExecutiveEngineHandle_t *)arg);

	case CM_SETMODE:
		return cmld_SetMode((CM_SetMode_t *)arg);

	case CM_GETREQUIREDCOMPONENTFILES:
		return cmld_GetRequiredComponentFiles(procPriv,
						      (CM_GetRequiredComponentFiles_t *)arg);

	case CM_MIGRATE:
		return cmld_Migrate((CM_Migrate_t *)arg);

	case CM_UNMIGRATE:
		return cmld_Unmigrate((CM_Unmigrate_t *)arg);

	case CM_SETUPRELINKAREA:
		return cmld_SetupRelinkArea(procPriv,
					    (CM_SetupRelinkArea_t *)arg);

	case CM_PUSHCOMPONENT:
		return cmld_PushComponent((CM_PushComponent_t *)arg);

	case CM_RELEASECOMPONENT:
		return cmld_ReleaseComponent((CM_ReleaseComponent_t *)arg);

		/*
		 * NMF CALLS (Host->MPC bindings)
		 */
	case CM_PUSHEVENTWITHSIZE: {
		CM_PushEventWithSize_t data;
		t_event_params_handle event;

		/* coverity[tainted_data_argument : FALSE] */
		if (copy_from_user(&data.in, (CM_PushEventWithSize_t*)arg, sizeof(data.in)))
			return -EFAULT;

		/* Take the lock to synchronize CM_ENGINE_AllocEvent()
		 * and CM_ENGINE_PushEvent()
		 */
		if (mutex_lock_killable(&procPriv->host2mpcLock))
			return -ERESTARTSYS;

		event = CM_ENGINE_AllocEvent(data.in.host2mpcId);
		if (event == NULL) {
			mutex_unlock(&procPriv->host2mpcLock);
			return put_user(CM_PARAM_FIFO_OVERFLOW,
					&((CM_PushEventWithSize_t*)arg)->out.error);
		}
		if (data.in.size != 0)
			/* coverity[tainted_data : FALSE] */
			if (copy_from_user(event, data.in.h, data.in.size)) {
				mutex_unlock(&procPriv->host2mpcLock);
				return -EFAULT; // TODO: what about the already allocated and acknowledged event!?!
			}

		data.out.error = CM_ENGINE_PushEvent(data.in.host2mpcId, event, data.in.methodIndex);
		mutex_unlock(&procPriv->host2mpcLock);
 
		/* copy error value back */
		return put_user(data.out.error, &((CM_PushEventWithSize_t*)arg)->out.error);
	}
	
		/*
		 * All private (internal) commands
		 */
	case CM_PRIVGETMPCMEMORYDESC:
		return cmld_PrivGetMPCMemoryDesc(procPriv, (CM_PrivGetMPCMemoryDesc_t *)arg);

	case CM_PRIVRESERVEMEMORY:
		return cmld_PrivReserveMemory(procPriv, arg);

	case CM_GETVERSION: {
		t_uint32 nmfversion = NMF_VERSION;
		return copy_to_user((void*)arg, &nmfversion, sizeof(nmfversion));
	}
	case CM_PRIV_GETBOARDVERSION: {
		enum board_version v = U8500_V2;
		return copy_to_user((void*)arg, &v, sizeof(v));
	}
	case CM_PRIV_ISCOMPONENTCACHEEMPTY:
		if (CM_ENGINE_IsComponentCacheEmpty())
			return 0;
		else
			return -ENOENT;
	case CM_PRIV_DEBUGFS_READY:
#if 0
		cmld_user_has_debugfs = true;
#endif
		return 0;
	case CM_PRIV_DEBUGFS_WAIT_DUMP:
		return 0;

	case CM_WRITECOMPONENTATTRIBUTE:
		return cmld_WriteComponentAttribute(procPriv,
            (CM_WriteComponentAttribute_t *)arg);

	default:
		pr_err("CM(%s): unsupported command %i\n", __func__, cmd);
		return -EINVAL;
	}

	return 0;
}

/** VMA open callback function
 */
static void cmld_vma_open(struct vm_area_struct* vma) {
	struct memAreaDesc_t* curr = (struct memAreaDesc_t*)vma->vm_private_data;

	atomic_inc(&curr->count);
}

/** VMA close callback function
 */
static void cmld_vma_close(struct vm_area_struct* vma) {
	struct memAreaDesc_t* curr = (struct memAreaDesc_t*)vma->vm_private_data;
	
	atomic_dec(&curr->count);
}

static struct vm_operations_struct cmld_remap_vm_ops = {
	.open = cmld_vma_open,
	.close = cmld_vma_close,
};

/** mmap implementation.
 * Remaps just once.
 * 
 * \return POSIX error code
 */
static int cmld_control_mmap(struct file *file, struct vm_area_struct *vma)
{
	unsigned long offset = vma->vm_pgoff << PAGE_SHIFT;
	struct list_head* listHead;
	struct list_head* cursor;
	struct cm_process_priv* procPriv = file->private_data;
	struct memAreaDesc_t* curr = NULL;
	unsigned int vma_size = vma->vm_end-vma->vm_start;

	listHead = &procPriv->memAreaDescList;

	if (lock_process(procPriv)) return -ERESTARTSYS;
	/* Make sure the memory area has not already been remapped */
	list_for_each(cursor, listHead) {
		curr = list_entry(cursor, struct memAreaDesc_t, list);
		/* For now, the user space aligns any requested physaddr to a page-size limit
		   This is not safe and must be fixed. But this is the only way to
		   minimize the allocated TCM memory, needed because of low amount of
		   TCM memory 
		   Another way is to add some more check before doing this mmap()
		   to allow this mmap, for example.
		   NOTE: this memory must be first reserved via the CM_PRIVRESERVEMEMORY ioctl()
		*/
		if ((curr->physAddr&PAGE_MASK) == offset &&
		    curr->tid == current->pid) {
			if (curr->userLogicalAddr) {
				unlock_process(procPriv);
				return -EINVAL; // already mapped!
			}
			/* reset the thread id value, to not confuse any further mmap() */
			curr->tid = 0;
			break;
		}
	}

	if (cursor == listHead) {
		unlock_process(procPriv);
		return -EINVAL; // no matching memory area descriptor found!
	}
	
	/* Very, very important to have consistent buffer transition */
	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP | VM_DONTCOPY);
	
	if (remap_pfn_range(vma, vma->vm_start, offset>>PAGE_SHIFT,
			    vma_size, vma->vm_page_prot)) {
		unlock_process(procPriv);
		return -EAGAIN;
	}
 
	/* Offset represents the physical address.
	 * Update the list entry filling in the logical address assigned to the user
	 */
	/*
	 * NOTE: here the useLogicalAddr is page-aligned, but not necessaly the
	 *       phycical address. We mmap() more than originaly requested by the
	 *       user, see in CM User Proxy (file cmsyscallwrapper.c)
	 */
	curr->userLogicalAddr = vma->vm_start;

	/* increment reference counter */
	atomic_inc(&curr->count);
	
	unlock_process(procPriv);

	/* set private data structure and callbacks */
	vma->vm_private_data = (void *)curr;
	vma->vm_ops = &cmld_remap_vm_ops;

	return 0;
}

/* Driver's release method for /dev/cm_channel */
static int cmld_channel_release(struct inode *inode, struct file *file)
{
	struct cm_channel_priv* channelPriv = file->private_data;
	struct cm_process_priv* procPriv = channelPriv->proc;

	/*
	 * The driver must guarantee that all related resources are released.
	 * Thus all these checks below are necessary to release all remaining
	 * resources still linked to this 'client', in case of abnormal process
	 * exit.
	 * => These are error cases !
	 * In the usual case, nothing should be done except the free of
	 * the cmPriv itself
	 */

	/* We don't need to synchronize here by using the skelListLock:
	   the list is only accessed during ioctl() and we can't be here
	   if an ioctl() is on-going */
	if (list_empty(&channelPriv->skelList)) {
		/* There is no pending MPC->HOST binding
		   => we can quietly delete the channel */
		tasklet_disable(&cmld_service_tasklet);
		mutex_lock(&channel_lock);
		list_del(&channelPriv->entry);
		mutex_unlock(&channel_lock);
		tasklet_enable(&cmld_service_tasklet);

		/* Free all remaining messages if any */
		freeMessages(channelPriv);

		/* Free the per-channel descriptor */
		OSAL_Free(channelPriv);
	} else {
		/*
		 * Uh: there are still some MPC->HOST binding but we don't have
		 * the required info to unbind them.
		 * => we must keep all skel structures because possibly used in
		 * OSAL_PostDfc (incoming callback msg). We flag the channel as
		 * closed to discard any new msg that will never be read anyway
		 */
		channelPriv->state = CHANNEL_CLOSED;

		/* Already Free all remaining messages if any,
		   they will never be read anyway */
		freeMessages(channelPriv);
	}

	kref_put(&procPriv->ref, freeProcessPriv);
	file->private_data = NULL;

	return 0;
}

/* Driver's release method for /dev/cm_control */
static int cmld_control_release(struct inode *inode, struct file *file)
{
	struct cm_process_priv* procPriv = file->private_data;

	kref_put(&procPriv->ref, freeProcessPriv);
	file->private_data = NULL;

	return 0;
}

static int cmld_control_open(struct file *file)
{
	struct cm_process_priv *procPriv = getProcessPriv();
	if (IS_ERR(procPriv))
		return PTR_ERR(procPriv);
	file->private_data = procPriv;
	return 0;
}

static int cmld_channel_open(struct file *file)
{
	struct cm_process_priv *procPriv = getProcessPriv();
	struct cm_channel_priv *channelPriv;

	if (IS_ERR(procPriv))
		return PTR_ERR(procPriv);

	channelPriv = (struct cm_channel_priv*)OSAL_Alloc(sizeof(*channelPriv));
	if (channelPriv == NULL) {
		kref_put(&procPriv->ref, freeProcessPriv);
		return -ENOMEM;
	}

	channelPriv->proc = procPriv;
	channelPriv->state = CHANNEL_OPEN;

	/* Initialize wait_queue, lists and mutexes */
	init_waitqueue_head(&channelPriv->waitq);
	INIT_LIST_HEAD(&channelPriv->messageQueue);
	INIT_LIST_HEAD(&channelPriv->skelList);
	spin_lock_init(&channelPriv->bh_lock);
	mutex_init(&channelPriv->msgQueueLock);
	mutex_init(&channelPriv->skelListLock);

	tasklet_disable(&cmld_service_tasklet);
	mutex_lock(&channel_lock);
	list_add(&channelPriv->entry, &channel_list);
	mutex_unlock(&channel_lock);
	tasklet_enable(&cmld_service_tasklet);

	file->private_data = channelPriv;
	return 0;
}

static ssize_t cmld_sxa_trace_read(struct file *file, char *buf, size_t count, loff_t *ppos)
{
	struct mpcConfig *mpc = file->private_data;
	size_t written = 0;
	struct t_nmf_trace trace;
	t_cm_trace_type traceType;
	struct mmdsp_trace mmdsp_tr = {
		.media = TB_MEDIA_FILE,
		.receiver_dev = TB_DEV_PC,
		.sender_dev = TB_DEV_TRACEBOX,
		.unused = TB_TRACEBOX,
		.receiver_obj = DEFAULT_RECEIVERR_OBJ,
		.sender_obj = DEFAULT_SENDER_OBJ,
		.transaction_id = 0,
		.message_id = TB_TRACE_MSG,
		.master_id = mpc->coreId+1,
		.channel_id = 0,
		.ost_version = OST_VERSION,
		.entity = ENTITY,
		.protocol_id = PROTOCOL_ID,
		.btrace_hdr_flag = 0,
		.btrace_hdr_subcategory = 0,
	};

	while ((count - written) >= sizeof(mmdsp_tr)) {
		traceType = CM_ENGINE_GetNextTrace(mpc->coreId, &trace);

		switch (traceType) {
		case CM_MPC_TRACE_READ_OVERRUN:
			mmdsp_tr.size =
				cpu_to_be16(offsetof(struct mmdsp_trace,
						     ost_version)
					    -offsetof(struct mmdsp_trace,
						      receiver_obj));
			mmdsp_tr.message_id = TB_TRACE_EXCEPTION_MSG;
			mmdsp_tr.ost_master_id = TB_EXCEPTION_LONG_OVRF_PACKET;
			if (copy_to_user(&buf[written], &mmdsp_tr,
					 offsetof(struct mmdsp_trace,
						  ost_version)))
				return -EFAULT;
			written += offsetof(struct mmdsp_trace, ost_version);
			if ((count - written) < sizeof(mmdsp_tr))
				break;
		case CM_MPC_TRACE_READ: {
			u16 param_nr = (u16)trace.paramOpt;
			u16 handle_valid = (u16)(trace.paramOpt >> 16);
			u32 to_write = offsetof(struct mmdsp_trace,
						parent_handle);
			mmdsp_tr.transaction_id = trace.revision%256;
			mmdsp_tr.message_id = TB_TRACE_MSG;
			mmdsp_tr.ost_master_id = OST_MASTERID;
			mmdsp_tr.timestamp = cpu_to_be64(trace.timeStamp);
			mmdsp_tr.timestamp2 = cpu_to_be64(trace.timeStamp);
			mmdsp_tr.component_id = cpu_to_be32(trace.componentId);
			mmdsp_tr.trace_id = cpu_to_be32(trace.traceId);
			mmdsp_tr.btrace_hdr_category = (trace.traceId>>16)&0xFF;
			mmdsp_tr.btrace_hdr_size = BTRACE_HEADER_SIZE
				+ sizeof(trace.params[0]) * param_nr;
			if (handle_valid) {
				mmdsp_tr.parent_handle = trace.parentHandle;
				mmdsp_tr.component_handle =
					trace.componentHandle;
				to_write += sizeof(trace.parentHandle)
					+ sizeof(trace.componentHandle);
				mmdsp_tr.btrace_hdr_size +=
					sizeof(trace.parentHandle)
					+ sizeof(trace.componentHandle);
			}
			mmdsp_tr.size =
				cpu_to_be16(to_write
					    + (sizeof(trace.params[0])*param_nr)
					    - offsetof(struct mmdsp_trace,
						       receiver_obj));
			mmdsp_tr.length = to_write
				+ (sizeof(trace.params[0])*param_nr)
				- offsetof(struct mmdsp_trace,
					   timestamp2);
			if (copy_to_user(&buf[written], &mmdsp_tr, to_write))
				return -EFAULT;
			written += to_write;
			/* write param */
			to_write = sizeof(trace.params[0]) * param_nr;
			if (copy_to_user(&buf[written], trace.params, to_write))
				return -EFAULT;
			written += to_write;
			break;
		}
		case CM_MPC_TRACE_NONE:
		default:
			if ((file->f_flags & O_NONBLOCK) || written)
				return written;
			spin_lock_bh(&mpc->trace_reader_lock);
			mpc->trace_reader = current;
			spin_unlock_bh(&mpc->trace_reader_lock);
			schedule_timeout_killable(msecs_to_jiffies(200));
			spin_lock_bh(&mpc->trace_reader_lock);
			mpc->trace_reader = NULL;
			spin_unlock_bh(&mpc->trace_reader_lock);
			if (signal_pending(current))
				return -ERESTARTSYS;
		}
	}
	return written;
}

/* Driver's release method for /dev/cm_sxa_trace */
static int cmld_sxa_trace_release(struct inode *inode, struct file *file)
{
	struct mpcConfig *mpc = file->private_data;
	atomic_dec(&mpc->trace_read_count);
	return 0;
}

static int cmld_sxa_trace_open(struct file *file, struct mpcConfig *mpc)
{
	if (atomic_add_unless(&mpc->trace_read_count, 1, 1) == 0)
		return -EBUSY;

	file->private_data = mpc;
	return 0;
}

static ssize_t cmld_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	switch (iminor(file_inode(file))) {
	case 1:
		return cmld_channel_read(file, buf, count, ppos);
	case 2:
	case 3:
		return cmld_sxa_trace_read(file, buf, count, ppos);
	default:
		return -EINVAL;
	}
}

static long cmld_unlocked_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (iminor(file_inode(file))) {
	case 0:
		return cmld_control_ioctl(file, cmd, arg);
	case 1:
		return cmld_channel_ioctl(file, cmd, arg);
	default:
		return -ENOTTY;
	}
}

static int cmld_mmap(struct file *file, struct vm_area_struct *vma)
{
	if (iminor(file_inode(file)) == 0)
		return cmld_control_mmap(file, vma);
	return -ENODEV;
}

static int cmld_flush(struct file *file, fl_owner_t id)
{
	if (iminor(file_inode(file)) == 1)
		return cmld_channel_flush(file, id);
	return 0;
}

static int cmld_release(struct inode *inode, struct file *file)
{
	switch (iminor(inode)) {
	case 0:
		return cmld_control_release(inode, file);
	case 1:
		return cmld_channel_release(inode, file);
	case 2:
	case 3:
		return cmld_sxa_trace_release(inode, file);
	default:
		return 0;
	}
}

/* driver open() call: specific */
static int cmld_open(struct inode *inode, struct file *file)
{
	switch (iminor(inode)) {
	case 0:
		return cmld_control_open(file);
	case 1:
		return cmld_channel_open(file);
	case 2:
		return cmld_sxa_trace_open(file, &osalEnv.mpc[SIA]);
	case 3:
		return cmld_sxa_trace_open(file, &osalEnv.mpc[SVA]);
	default:
		return -ENOSYS;
	}
}

static void hsem_events_tasklet_handler(struct tasklet_struct *t)
{
	CM_ProcessMpcEvent(ARM_CORE_ID);
	enable_irq(osalEnv.hsem_irq);
}

static void mpc_events_tasklet_handler(struct tasklet_struct *t)
{
	struct mpcConfig *mpc = from_tasklet(mpc, t, tasklet);
	CM_ProcessMpcEvent(mpc->coreId);
	enable_irq(mpc->interrupt0);
}

static irqreturn_t hsem_events_irq_handler(int irq, void *data)
{
	disable_irq_nosync(irq);
	tasklet_schedule(&osalEnv.hsem_tasklet);
	return IRQ_HANDLED;
}

static irqreturn_t mpc_events_irq_handler(int irq, void *data)
{
	struct mpcConfig *mpc = data;
	disable_irq_nosync(irq);
	tasklet_schedule(&mpc->tasklet);
	return IRQ_HANDLED;
}

static irqreturn_t panic_handler(int irq, void *idx)
{
	set_bit((unsigned long)idx, &service_tasklet_data);
	disable_irq_nosync(irq);
	tasklet_schedule(&cmld_service_tasklet);
	return IRQ_HANDLED;
}

/** Driver's operations
 */
static struct file_operations cmld_fops = {
	.owner		=	THIS_MODULE,
	.open		=	cmld_open,
	.read		=	cmld_read,
	.unlocked_ioctl	=	cmld_unlocked_ioctl,
	.mmap		=	cmld_mmap,
	.flush		=	cmld_flush,
	.release	=	cmld_release,
};

static int configureMpc(struct platform_device *pdev, unsigned i, t_cfg_allocator_id *dataAllocId)
{
	int err;
	t_cm_system_address mpcSystemAddress;
	t_nmf_memory_segment codeSegment, dataSegment;
	t_cfg_allocator_id codeAllocId;
	t_cm_domain_id eeDomainId;
	t_cm_domain_memory eeDomain = INIT_DOMAIN;
	char regulator_name[14];

	getMpcSystemAddress(i, &mpcSystemAddress);
	getMpcSdramSegments(i, &codeSegment, &dataSegment);

	err = CM_ENGINE_AddMpcSdramSegment(&codeSegment, &codeAllocId, "Code");
	if (err != CM_OK) {
		pr_err("CM_ENGINE_AddMpcSdramSegment() error code: %d\n", err);
		return -EAGAIN;
	}

	if ((osalEnv.mpc[i].sdram_data.data != osalEnv.mpc[0].sdram_data.data)
	    || *dataAllocId == -1) {
		err = CM_ENGINE_AddMpcSdramSegment(&dataSegment, dataAllocId, "Data");
		if (err != CM_OK) {
			pr_err("CM_ENGINE_AddMpcSdramSegment() error code: %d\n", err);
			return -EAGAIN;
		}
	}

	eeDomain.coreId            = osalEnv.mpc[i].coreId;
	eeDomain.sdramCode.offset  = 0x0;
	eeDomain.sdramData.offset  = 0x0;
	eeDomain.sdramCode.size    = 0x8000;
	eeDomain.sdramData.size    = 0x40000;
	eeDomain.esramCode.size    = 0x4000;
	eeDomain.esramData.size    = 0x40000;
	err = CM_ENGINE_CreateMemoryDomain(NMF_CORE_CLIENT, &eeDomain, &eeDomainId);
	if (err != CM_OK) {
		pr_err("Create EE domain on %s failed with error code: %d\n", osalEnv.mpc[i].name, err);
		return -EAGAIN;
	}

	err = CM_ENGINE_ConfigureMediaProcessorCore(
		osalEnv.mpc[i].coreId,
		osalEnv.mpc[i].eeId,
		(cfgSemaphoreTypeHSEM ? SYSTEM_SEMAPHORES : LOCAL_SEMAPHORES),
		osalEnv.mpc[i].nbYramBanks,
		&mpcSystemAddress,
		eeDomainId,
		codeAllocId,
		*dataAllocId);

	if (err != CM_OK) {
		pr_err("CM_ConfigureMediaProcessorCore failed with error code: %d\n", err);
		return -EAGAIN;
	}

	if (!cfgSemaphoreTypeHSEM) {
		tasklet_setup(&osalEnv.mpc[i].tasklet, mpc_events_tasklet_handler);
		err = request_irq(osalEnv.mpc[i].interrupt0, mpc_events_irq_handler, 0,
				  osalEnv.mpc[i].name, &osalEnv.mpc[i]);
		if (err != 0) {
			pr_err("CM: request_irq failed irq0 %i for %s (%i)\n",
			       osalEnv.mpc[i].interrupt0, osalEnv.mpc[i].name, err);
			return err;
		}
	}

	err = request_irq(osalEnv.mpc[i].interrupt1, panic_handler, 0,
			  osalEnv.mpc[i].name, (void *)(unsigned long)i);
	if (err != 0) {
		pr_err("CM: request_irq failed irq1 %i for %s (%i)\n",
		       osalEnv.mpc[i].interrupt1, osalEnv.mpc[i].name, err);
		if (!cfgSemaphoreTypeHSEM)
			free_irq(osalEnv.mpc[i].interrupt0, &osalEnv.mpc[i]);
		return err;
	}

	snprintf(regulator_name, sizeof(regulator_name), "%s-mmdsp", osalEnv.mpc[i].name);
	osalEnv.mpc[i].mmdsp_regulator = devm_regulator_get(&pdev->dev, regulator_name);
	if (IS_ERR(osalEnv.mpc[i].mmdsp_regulator)) {
		long rerr = PTR_ERR(osalEnv.mpc[i].mmdsp_regulator);
		pr_err("CM: Error retrieving regulator %s: %ld\n", regulator_name, rerr);
		osalEnv.mpc[i].mmdsp_regulator = NULL;
		return rerr;
	}
	snprintf(regulator_name, sizeof(regulator_name), "%s-pipe", osalEnv.mpc[i].name);
	osalEnv.mpc[i].pipe_regulator = devm_regulator_get(&pdev->dev, regulator_name);
	if (IS_ERR(osalEnv.mpc[i].pipe_regulator)) {
		long rerr = PTR_ERR(osalEnv.mpc[i].pipe_regulator);
		pr_err("CM: Error retrieving regulator %s: %ld\n", regulator_name, rerr);
		osalEnv.mpc[i].pipe_regulator = NULL;
		return rerr;
	}
	return 0;
}

static void free_mpc_irqs(int max_mpc)
{
	int i;
	for (i = 0; i < max_mpc; i++) {
		if (!cfgSemaphoreTypeHSEM)
			free_irq(osalEnv.mpc[i].interrupt0, &osalEnv.mpc[i]);
		free_irq(osalEnv.mpc[i].interrupt1, (void *)(unsigned long)i);
	}
}

static int cmld_probe(struct platform_device *pdev)
{
	int err;
	unsigned i = 0;
	dev_t dev;
	t_cfg_allocator_id dataAllocId = -1;
	void __iomem *htim_base = NULL;
	t_nmf_hw_mapping_desc nmfHwMappingDesc;
	t_nmf_config_desc nmfConfigDesc = { cfgCommunicationLocationInSDRAM ? COMS_IN_SDRAM : COMS_IN_ESRAM };

	osalEnv.dev = &pdev->dev;
	err = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (err)
		return err;

	osalEnv.mpc[SVA].interrupt0 = platform_get_irq_byname(pdev, "sva");
	osalEnv.mpc[SVA].interrupt1 = platform_get_irq_byname(pdev, "sva2");
	osalEnv.mpc[SIA].interrupt0 = platform_get_irq_byname(pdev, "sia");
	osalEnv.mpc[SIA].interrupt1 = platform_get_irq_byname(pdev, "sia2");
	osalEnv.hsem_irq = platform_get_irq_byname(pdev, "hsem");
	if (osalEnv.mpc[SVA].interrupt0 < 0 || osalEnv.mpc[SVA].interrupt1 < 0 ||
	    osalEnv.mpc[SIA].interrupt0 < 0 || osalEnv.mpc[SIA].interrupt1 < 0 ||
	    osalEnv.hsem_irq < 0) {
		dev_err(&pdev->dev, "missing IRQs in DT\n");
		return -EINVAL;
	}

	osalEnv.bml_clk = devm_clk_get_optional(&pdev->dev, "bml");
	if (IS_ERR(osalEnv.bml_clk))
		return PTR_ERR(osalEnv.bml_clk);
	osalEnv.ipi2c_clk = devm_clk_get_optional(&pdev->dev, "ipi2c");
	if (IS_ERR(osalEnv.ipi2c_clk))
		return PTR_ERR(osalEnv.ipi2c_clk);

	prcmu_base = ioremap(U8500_PRCMU_BASE, SZ_4K);
	prcmu_tcdm_base = ioremap(U8500_PRCMU_TCDM_BASE, SZ_4K);
	htim_base = ioremap(U8500_CR_BASE, SZ_4K);
	if (!prcmu_base || !prcmu_tcdm_base || !htim_base) {
		err = -ENOMEM;
		goto out;
	}
	iowrite32((1 << 26) | ioread32(htim_base), htim_base);
	iounmap(htim_base);
	htim_base = NULL;

	err = init_config();
	if (err)
		goto out;

	err = remapRegions();
	if (err)
		goto out;

	cmld_class = class_create("cm");
	if (IS_ERR(cmld_class)) {
		err = PTR_ERR(cmld_class);
		goto out;
	}

	err = alloc_chrdev_region(&dev, 0, ARRAY_SIZE(cmld_devname), "cm");
	if (err)
		goto out_destroy_class;
	cmld_major = MAJOR(dev);

	cdev_init(&cmld_cdev, &cmld_fops);
	cmld_cdev.owner = THIS_MODULE;
	err = cdev_add(&cmld_cdev, dev, ARRAY_SIZE(cmld_devname));
	if (err)
		goto out_destroy_chrdev;

	for (i = 0; i < ARRAY_SIZE(cmld_devname); i++) {
		cmld_dev[i] = device_create(cmld_class, &pdev->dev, MKDEV(cmld_major, i), NULL,
					    "%s", cmld_devname[i]);
		if (IS_ERR(cmld_dev[i])) {
			err = PTR_ERR(cmld_dev[i]);
			goto out_destroy_device;
		}
	}

	osalEnv.esram_regulator[ESRAM_12] = devm_regulator_get(&pdev->dev, "esram12");
	if (IS_ERR(osalEnv.esram_regulator[ESRAM_12])) {
		err = PTR_ERR(osalEnv.esram_regulator[ESRAM_12]);
		goto out_destroy_device;
	}
	osalEnv.esram_regulator[ESRAM_34] = devm_regulator_get(&pdev->dev, "esram34");
	if (IS_ERR(osalEnv.esram_regulator[ESRAM_34])) {
		err = PTR_ERR(osalEnv.esram_regulator[ESRAM_34]);
		goto out_destroy_device;
	}

	getNmfHwMappingDesc(&nmfHwMappingDesc);
	err = CM_ENGINE_Init(&nmfHwMappingDesc, &nmfConfigDesc);
	if (err != CM_OK) {
		pr_err("CM: CM_Init failed with error code: %d\n", err);
		err = -EAGAIN;
		goto out_destroy_device;
	}

	pr_info("Initialize NMF %d.%d.%d Component Manager (CM %d)\n",
		VERSION_MAJOR(NMF_VERSION), VERSION_MINOR(NMF_VERSION),
		VERSION_PATCH(NMF_VERSION), CMDRIVER_PATCH_VERSION);

	for (i = 0; i < NB_MPC; i++) {
		err = configureMpc(pdev, i, &dataAllocId);
		if (err)
			goto out_all;
	}

	if (cfgSemaphoreTypeHSEM) {
		tasklet_setup(&osalEnv.hsem_tasklet, hsem_events_tasklet_handler);
		err = request_irq(osalEnv.hsem_irq, hsem_events_irq_handler, 0, "hwsem", NULL);
		if (err) {
			pr_err("CM: request_irq failed for hwsem irq %i (%i)\n", osalEnv.hsem_irq, err);
			goto out_all;
		}
	}

	err = cmdma_init();
	if (err == 0)
		return 0;

	if (cfgSemaphoreTypeHSEM)
		free_irq(osalEnv.hsem_irq, NULL);
out_all:
	free_mpc_irqs(i);
	CM_ENGINE_Destroy();
	i = ARRAY_SIZE(cmld_devname);
out_destroy_device:
	while (i--)
		device_destroy(cmld_class, MKDEV(cmld_major, i));
	cdev_del(&cmld_cdev);
out_destroy_chrdev:
	unregister_chrdev_region(dev, ARRAY_SIZE(cmld_devname));
out_destroy_class:
	class_destroy(cmld_class);
out:
	unmapRegions();
	if (htim_base)
		iounmap(htim_base);
	if (prcmu_base)
		iounmap(prcmu_base);
	if (prcmu_tcdm_base)
		iounmap(prcmu_tcdm_base);
	return err;
}

static void cmld_remove(struct platform_device *pdev)
{
	unsigned i;

	if (cfgSemaphoreTypeHSEM) {
		free_irq(osalEnv.hsem_irq, NULL);
		tasklet_kill(&osalEnv.hsem_tasklet);
	}
	free_mpc_irqs(NB_MPC);
	tasklet_kill(&cmld_service_tasklet);
	for (i = 0; i < ARRAY_SIZE(cmld_devname); i++)
		device_destroy(cmld_class, MKDEV(cmld_major, i));
	cdev_del(&cmld_cdev);
	unregister_chrdev_region(MKDEV(cmld_major, 0), ARRAY_SIZE(cmld_devname));
	class_destroy(cmld_class);
	CM_ENGINE_Destroy();
	cmdma_destroy();
	unmapRegions();
	if (prcmu_base)
		iounmap(prcmu_base);
	if (prcmu_tcdm_base)
		iounmap(prcmu_tcdm_base);
}

static const struct of_device_id cmld_of_match[] = {
	{ .compatible = "stericsson,db8500-cm" },
	{ }
};
MODULE_DEVICE_TABLE(of, cmld_of_match);

static struct platform_driver cmld_driver = {
	.probe = cmld_probe,
	.remove = cmld_remove,
	.driver = {
		.name = "db8500-cm",
		.of_match_table = cmld_of_match,
	},
};
module_platform_driver(cmld_driver);

MODULE_AUTHOR("David Siorpaes");
MODULE_AUTHOR("Wolfgang Betz");
MODULE_AUTHOR("Pierre Peiffer");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Nomadik Multiprocessing Framework Component Manager Linux driver");
