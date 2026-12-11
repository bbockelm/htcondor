#!/usr/bin/env pytest

# An OCU can say which other users' jobs may borrow it while it is idle.
#
# An idle OCU claim can be lent out.  The rule used to be fixed: any job that
# set OCUWilling could take it.  OCUBorrowerStart on the OCU request lets the
# OCU's owner say more than that.  It is evaluated by the schedd against the
# same SLOT/OWNER/JOB scopes as START_VANILLA_UNIVERSE.
#
# Absent, the default is OCU_BORROWER_START_DEFAULT, and absent that,
# JOB.OCUWilling =?= true -- which is what the code did unconditionally
# before, so an OCU that says nothing behaves as it always has.
#
# The scenario follows test_ocu_borrowing: alice owns one 1-cpu OCU on a
# 4-cpu machine and has a terrible priority factor, and bob fills the other
# three cpus, so a borrower can only run by borrowing alice's OCU.  bob then
# volunteers twice, once without BorrowMe and once with.
#
# Parametrized on whether the OCU sets an expression:
#
#   custom    OCUBorrowerStart demands BorrowMe as well as OCUWilling, so
#             the plain volunteer must stay idle.
#   default   the OCU says nothing, so the plain volunteer must borrow, the
#             way OCUs behaved before the expression existed.
#
# It is the same job either way, so the expression is the only thing that
# differs between a volunteer that borrows and one that does not.
#
# The borrower has to be a different user from the OCU's owner.  A job of the
# owner's is not a borrower at all: it takes the owner branch of
# FindRunnableJob and needs OCUWanted.

import logging

import classad2 as classad

from ornithology import *

from ocu_helpers import *

logger = logging.getLogger(__name__)
logger.setLevel(logging.DEBUG)

# What the "custom" OCU asks of a borrower: volunteered AND carrying BorrowMe.
BORROWER_START = "JOB.OCUWilling =?= true && JOB.BorrowMe =?= true"

# Long enough for many negotiation cycles at NEGOTIATOR_INTERVAL = 2.
WATCH = 45


@config(params={"custom": True, "default": False})
def sets_expression(request):
	return request.param


@standup
def condor(test_dir, sets_expression):
	name = "condor-custom" if sets_expression else "condor-default"
	with Condor(test_dir / name, config=base_config(DEFAULT_PREEMPTION)) as condor:
		yield condor


@action
def users(condor, test_dir):
	return {u: User(condor, test_dir, u) for u in ("alice", "bob")}


@action
def alice_anchor(condor, test_dir, users, path_to_sleep):
	"""A held job, purely so the schedd has a user record for alice: an OCU
	hangs off one and cannot be created without it."""
	return users["alice"].submit(sleep_job(path_to_sleep, test_dir, 1,
		log_name="alice_anchor.log", extra={"hold": "True"}))


@action
def the_ocu(condor, alice_anchor, sets_expression):
	# A terrible priority factor for the OCU's owner, as in
	# test_ocu_borrowing: nothing here should depend on alice outranking bob.
	set_priority_factor(condor, "alice", 1000000)
	extra = None
	if sets_expression:
		extra = {"OCUBorrowerStart": classad.ExprTree(BORROWER_START)}
	result = create_ocu(condor, "alice", extra=extra)
	assert result["Result"] == 0, result
	ocu_id = int(result["OCUId"])
	wait_ocus_state(condor, [ocu_id], "I")
	return ocu_id


@action
def ocu_slot_name(condor, the_ocu):
	return list(wait_ocu_slots(condor, 1).keys())[0]


@action
def bob_fill(condor, test_dir, users, path_to_sleep, ocu_slot_name):
	"""Fill the three cpus the OCU is not holding, so that a borrower which
	runs can only be running on the OCU's slot."""
	cluster = users["bob"].submit(sleep_job(path_to_sleep, test_dir, 3600,
		log_name="bob_fill.log"), count=3)
	wait_cluster(condor, cluster, {2}, timeout=120)
	return cluster


def running_ad(condor, cluster, timeout):
	"""The job's ad once it is running on a slot, or None if it never gets
	there.  JobStatus goes to 2 when the shadow is spawned; RemoteHost and
	the machine attrs follow once the job is activated on the slot."""
	try:
		ads = wait_for(lambda: [ad for ad in job_ads(condor, cluster)
				if ad["JobStatus"] == 2 and ad.get("RemoteHost")],
			timeout=timeout, what=f"cluster {cluster} running")
	except AssertionError:
		return None
	return ads[0]


def wait_claim_idle(condor, slot_name, timeout=90):
	"""Wait for the OCU's claim to be idle again, so that the next volunteer
	has something to borrow."""
	def check():
		slots = ocu_slots(condor)
		ad = slots.get(slot_name)
		return slots if ad is not None and ad.get("Activity") == "Idle" else None
	return wait_for(check, timeout=timeout,
		what=f"{slot_name} holding an idle OCU claim again")


@action
def plain_volunteer(condor, test_dir, users, path_to_sleep, bob_fill, ocu_slot_name):
	"""bob volunteers with OCUWilling, carrying no BorrowMe."""
	cluster = users["bob"].submit(sleep_job(path_to_sleep, test_dir, 3600,
		log_name="bob_plain_volunteer.log", extra={"+OCUWilling": "true"}))
	ad = running_ad(condor, cluster, WATCH)
	logger.info("plain volunteer: %s",
		f"ran on {ran_on(ad)}" if ad else f"never ran in {WATCH}s")

	# Take it away again, so the claim is idle for the next volunteer whether
	# or not this one was let onto it.
	rv = users["bob"].run(["condor_rm", str(cluster)])
	assert rv.returncode == 0, f"condor_rm failed: {rv.stdout} {rv.stderr}"
	wait_claim_idle(condor, ocu_slot_name)
	return ad


@action
def borrowme_volunteer(condor, test_dir, users, path_to_sleep, plain_volunteer,
		ocu_slot_name):
	"""bob volunteers again, this time carrying BorrowMe.  Both the custom
	expression and the default admit this one."""
	cluster = users["bob"].submit(sleep_job(path_to_sleep, test_dir, 3600,
		log_name="bob_borrowme_volunteer.log",
		extra={"+OCUWilling": "true", "+BorrowMe": "true"}))
	ad = running_ad(condor, cluster, WATCH)
	logger.info("BorrowMe volunteer: %s",
		f"ran on {ran_on(ad)}" if ad else f"never ran in {WATCH}s")
	return ad


class TestOCUBorrowerStart:
	def test_plain_volunteer_obeys_the_expression(self, plain_volunteer,
			ocu_slot_name, sets_expression):
		"""OCUWilling alone is enough for an OCU that asked nothing more, and
		not enough for one that asked for BorrowMe.  The same job either way,
		so the expression is the only thing deciding."""
		if sets_expression:
			assert plain_volunteer is None, (
				"a volunteer the OCU's borrower expression refuses ran anyway, "
				f"on {ran_on(plain_volunteer)}; the expression was "
				f"{BORROWER_START!r}: {plain_volunteer}")
		else:
			assert plain_volunteer is not None, (
				"an OCU that set no borrower expression refused a plain "
				"OCUWilling volunteer, which is how OCUs behaved before the "
				f"expression existed; it never ran in {WATCH}s")
			assert ran_on(plain_volunteer) == ocu_slot_name, plain_volunteer
			assert plain_volunteer.get("MachineAttrOCU0") is True, plain_volunteer

	def test_borrowme_volunteer_borrows(self, borrowme_volunteer, ocu_slot_name):
		"""A volunteer that both the custom expression and the default admit
		runs, and runs on the OCU's own slot -- the only place it could, the
		other three cpus being full."""
		assert borrowme_volunteer is not None, (
			f"a volunteer carrying BorrowMe never borrowed the idle OCU "
			f"in {WATCH}s")
		assert ran_on(borrowme_volunteer) == ocu_slot_name, borrowme_volunteer
		assert borrowme_volunteer.get("MachineAttrOCU0") is True, borrowme_volunteer
