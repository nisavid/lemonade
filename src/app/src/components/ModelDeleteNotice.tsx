import React, { useEffect, useState } from 'react';
import { deleteNoticeStore } from '../features/models/deleteNoticeStore';
import { useI18n } from '../i18n';
import { Icon } from './Icon';

const ModelDeleteNotice: React.FC = () => {
  const { t } = useI18n();
  const [notices, setNotices] = useState(() => deleteNoticeStore.snapshot());

  useEffect(() => deleteNoticeStore.subscribe(setNotices), []);

  if (notices.length === 0) return null;

  const role = notices.some(notice => notice.failed) ? 'alert' : 'status';
  // Keyed by role because screen readers can miss a role that changes on an existing live region.
  return (
    <div key={role} className="manager__toast manager__toast--delete" role={role}>
      <div className="manager__toast-message" tabIndex={0}>
        {notices.map(notice => <div key={notice.key}>{notice.text(t)}</div>)}
      </div>
      <button
        type="button"
        className="manager__toast-dismiss"
        onClick={() => deleteNoticeStore.dismiss()}
        aria-label={t('Dismiss notification')}
        title={t('Dismiss')}
      >
        <Icon name="x" size={14} aria-hidden="true" />
      </button>
    </div>
  );
};

export default ModelDeleteNotice;
